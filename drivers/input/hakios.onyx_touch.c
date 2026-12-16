/*
 * First-stage touchscreen discovery for Xiaomi Onyx (Redmi Turbo 4 Pro / POCO F7).
 *
 * The phone uses an NT38771 on QUPv3 SE4 SPI. Android recovery identifies it as
 * PID 0x5998 and uses an event buffer at controller address 0x031400.
 *
 * `onyx_touch_probe=1 onyx_touch_geni=1` enables the firmware-free, polled
 * report reader after iOS is already up.  It uses QUPv3/GENI FIFO mode, as
 * OrangeFox does; touching an unclocked serial engine resets this phone.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern processor_t thread_bind(processor_t processor);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
extern processor_t processor_array[];
extern unsigned int real_ncpus;
#ifndef VM_WIMG_POSTED
#define VM_WIMG_POSTED 0x27u /* Device-nGnRE: non-gathering, non-reordering, early write ack */
#endif
#ifndef MAXPRI_KERNEL
#define MAXPRI_KERNEL 95
#endif
extern void loader_log_putc(char c);
extern uint64_t kvtophys(vm_offset_t va);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);

/* Keep every Onyx touch line in the resident loader log as well as on screen. */
static int
onyx_touch_say(const char *format, ...) __printflike(1, 2);

static int
onyx_touch_say(const char *format, ...)
{
	char line[512];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

/* All diagnostics below must survive a loader-return test. */
#define printf onyx_touch_say

#define ONYX_TLMM_PHYS           0x0f100000UL
#define ONYX_TLMM_SIZE           0x100000UL
#define ONYX_GPIO_EGPIO_PRESENT  (1u << 11)
#define ONYX_GPIO_EGPIO_ENABLE   (1u << 12)
#define ONYX_GCC_PHYS            0x00100000UL
#define ONYX_GCC_SIZE            0x60000UL
#define ONYX_SE4_PHYS            0x00a90000UL
#define ONYX_SE_SIZE             0x4000UL
#define ONYX_GPI1_PHYS           0x00a00000UL
#define ONYX_GPI_SIZE            0x60000UL
#define ONYX_APPS_SMMU_PHYS      0x15000000UL
#define ONYX_GPI_STREAM          0x00b6U

#define GPIO_CFG(base, n)        ((base) + 0x1000UL * (n))
#define GPIO_IO(base, n)         ((base) + 0x1000UL * (n) + 4)
#define GENI_FORCE_DEFAULT(base) ((base) + 0x020)
#define GENI_OUTPUT_CTRL(base)   ((base) + 0x024)
#define GENI_CGC_CTRL(base)      ((base) + 0x028)
#define GENI_STATUS(base)        ((base) + 0x040)
#define GENI_SER_M_CLK_CFG(base) ((base) + 0x048)
#define GENI_IF_DISABLE_RO(base) ((base) + 0x064)
#define GENI_FW_REVISION_RO(base) ((base) + 0x068)
#define GENI_CLK_SEL(base)       ((base) + 0x07c)
#define SPI_CPHA(base)           ((base) + 0x224)
#define SPI_LOOPBACK(base)       ((base) + 0x22c)
#define SPI_CPOL(base)           ((base) + 0x230)
#define SPI_DEMUX_OUTPUT_INV(base) ((base) + 0x24c)
#define SPI_DEMUX_SEL(base)      ((base) + 0x250)
#define GENI_BYTE_GRAN(base)     ((base) + 0x254)
#define GENI_DMA_MODE_EN(base)   ((base) + 0x258)
#define SPI_TRANS_CFG(base)      ((base) + 0x25c)
#define GENI_TX_PACKING_CFG0(base) ((base) + 0x260)
#define GENI_TX_PACKING_CFG1(base) ((base) + 0x264)
#define SPI_WORD_LEN(base)       ((base) + 0x268)
#define SPI_TX_TRANS_LEN(base)   ((base) + 0x26c)
#define SPI_RX_TRANS_LEN(base)   ((base) + 0x270)
#define SPI_DELAY_COUNTERS(base) ((base) + 0x278)
#define GENI_RX_PACKING_CFG0(base) ((base) + 0x284)
#define GENI_RX_PACKING_CFG1(base) ((base) + 0x288)
#define GENI_M_CMD0(base)        ((base) + 0x600)
#define GENI_M_CMD_CTRL(base)    ((base) + 0x604)
#define GENI_M_IRQ_STATUS(base)  ((base) + 0x610)
#define GENI_M_IRQ_EN(base)      ((base) + 0x614)
#define GENI_M_IRQ_CLEAR(base)   ((base) + 0x618)
#define GENI_S_IRQ_CLEAR(base)   ((base) + 0x648)
#define GENI_TX_FIFO(base)       ((base) + 0x700)
#define GENI_RX_FIFO(base)       ((base) + 0x780)
#define GENI_TX_FIFO_STATUS(base) ((base) + 0x800)
#define GENI_RX_FIFO_STATUS(base) ((base) + 0x804)
#define GENI_TX_WATERMARK(base)  ((base) + 0x80c)
#define GENI_RX_WATERMARK(base)  ((base) + 0x810)
#define GENI_RX_RFR_WATERMARK(base) ((base) + 0x814)
#define SE_DMA_TX_IRQ_CLR(base)  ((base) + 0xc44)
#define SE_DMA_RX_IRQ_CLR(base)  ((base) + 0xd44)
#define SE_GSI_EVENT_EN(base)    ((base) + 0xe18)
#define SE_IRQ_EN(base)          ((base) + 0xe1c)
#define SE_HW_PARAM_0(base)      ((base) + 0xe24)
#define SE_DMA_GENERAL_CFG(base) ((base) + 0xe30)

#define ONYX_GCC_VOTE(base)      ((base) + 0x52008)
#define ONYX_GCC_M_AHB_CBCR(base) ((base) + 0x23000)
#define ONYX_GCC_S_AHB_CBCR(base) ((base) + 0x23004)
#define ONYX_GCC_SE4_CBCR(base)  ((base) + 0x183cc)
#define ONYX_GCC_SE4_CMD(base)   ((base) + 0x183dc)
#define ONYX_GCC_SE4_CFG(base)   ((base) + 0x183e0)
#define ONYX_GCC_SE4_DFSR(base)  ((base) + 0x183f0)
#define ONYX_GCC_SE4_PERF_CFG(base, n) ((base) + 0x183f8 + 4 * (n))
#define ONYX_GCC_SE4_PERF_M(base, n) ((base) + 0x18438 + 4 * (n))
#define ONYX_GCC_SE4_PERF_N(base, n) ((base) + 0x18478 + 4 * (n))

#define ONYX_GCC_QUP_VOTES       ((1u << 18) | (1u << 19) | (1u << 20) | (1u << 21))
#define ONYX_GCC_SE4_VOTE        (1u << 26)
#define ONYX_CLOCK_OFF           (1u << 31)
#define ONYX_XO_HZ               19200000U
#define ONYX_NVT_SPI_HZ          19200000U
#define ONYX_PIN_FUNCTION_SPI    1

/*
 * Onyx GPI1 uses the SM8735 layout from its stock msm_gpi driver.  The
 * previous port borrowed an older device's 0x10000 execution-environment
 * window and consequently sent commands into the wrong register bank.
 *
 * The live DT makes GPII 1 the first dynamically allocatable instance
 * (gpii-mask = 0x1e; SE4 requests dynamic DMA channels).  Context arrays are
 * at 0x20000 + 0x4000 * GPII in the driver register specification.  Its
 * qcom,gpi-ee-offset handling deliberately shifts the execution-engine base
 * back by 0x10000, so the mapped GPI1 addresses below include that shift.
 */
#define ONYX_GPII                 1UL
#define ONYX_GPI_EE_OFFSET        0x10000UL
#define GPI_GPII_BASE             (0x4000UL * ONYX_GPII)
#define GPI_EXEC(offset)          ((offset) - ONYX_GPI_EE_OFFSET + GPI_GPII_BASE)
#define GPI_CH_CONTEXT(k)         (GPI_EXEC(0x20000UL) + 0x80UL * (k))
#define GPI_EV_CONTEXT            GPI_EXEC(0x21000UL)
#define GPI_CH_DOORBELL(k)        (GPI_EXEC(0x22000UL) + 0x08UL * (k))
#define GPI_EV_DOORBELL           GPI_EXEC(0x22100UL)
#define GPI_CH_CMD                GPI_EXEC(0x23008UL)
#define GPI_EV_CMD                GPI_EXEC(0x23010UL)
#define GPI_IRQ_TYPE              GPI_EXEC(0x23080UL)
#define GPI_IRQ_MASK              GPI_EXEC(0x23088UL)
#define GPI_CH_IRQ                GPI_EXEC(0x23090UL)
#define GPI_EV_IRQ                GPI_EXEC(0x23094UL)
#define GPI_IEOB_IRQ              GPI_EXEC(0x230b0UL)
#define GPI_GLOB_IRQ              GPI_EXEC(0x23100UL)
#define GPI_GPII_IRQ              GPI_EXEC(0x23118UL)
#define GPI_ERROR_LOG             GPI_EXEC(0x23200UL)
#define GPI_CH_SCRATCH(k, n)      (GPI_EXEC(0x20060UL) + 0x80UL * (k) + 4UL * (n))
#define GPI_CH_QOS(k)             (GPI_EXEC(0x2005cUL) + 0x80UL * (k))

#define GPI_CONTEXT_STATE(v)     (((v) >> 20) & 0xf)
#define GPI_CONTEXT_CONFIG(size, event, direction, protocol) \
	((uint32_t)(size) << 24 | (uint32_t)(event) << 14 | (uint32_t)(direction) << 3 | (protocol))
#define GPI_EVENT_CONFIG(size)   ((uint32_t)(size) << 24 | 1u << 16 | 2u)
#define GPI_CH_CMD_VALUE(op, ch) ((uint32_t)(op) << 24 | (ch))
#define GPI_EV_CMD_VALUE(op)     ((uint32_t)(op) << 24)
#define GPI_CH_ALLOCATE          0u
#define GPI_CH_START             1u
#define GPI_CH_DEALLOCATE        10u
#define GPI_EV_ALLOCATE          0u
#define GPI_EV_DEALLOCATE        10u

#define ONYX_GPI_IOVA            0x001d0000ULL
#define ONYX_GPI_POOL_BYTES      0x00010000U
#define ONYX_GPI_EVENT_OFF       0x0000U
#define ONYX_GPI_TX_OFF          0x1000U
#define ONYX_GPI_RX_OFF          0x2000U
#define ONYX_GPI_TX_DATA_OFF     0x3000U
#define ONYX_GPI_RX_DATA_OFF     0x4000U
#define ONYX_GPI_EVENT_LEN       2048U
#define ONYX_GPI_RING_LEN        1024U
#define ONYX_GPI_TRE_BYTES       16U
#define ONYX_GPI_TX_ONLY         1U
#define ONYX_GPI_FULL_DUPLEX     3U
#define ONYX_GPI_EVENT_COMPLETE  0x22U

#define SMMU_SCR0                0x000UL
#define SMMU_IDR0                0x020UL
#define SMMU_IDR1                0x024UL
#define SMMU_SGFSR               0x048UL
#define SMMU_SGFSYNR1            0x054UL
#define SMMU_SMR(n)              (0x800UL + 4UL * (n))
#define SMMU_S2CR(n)             (0xc00UL + 4UL * (n))
#define SMMU_CB_SCTLR            0x000UL
#define SMMU_CB_TTBR0            0x020UL
#define SMMU_CB_FSR              0x058UL
#define SMMU_CB_FAR              0x060UL
#define SMMU_CB_FSYNR0           0x068UL
#define SMMU_CBAR(n)             (4UL * (n))
#define SMMU_CBA2R(n)            (0x800UL + 4UL * (n))
#define SMMU_CB_TCR2             0x010UL
#define SMMU_CB_TTBR1            0x028UL
#define SMMU_CB_TCR              0x030UL
#define SMMU_CB_MAIR0            0x038UL
#define SMMU_CB_MAIR1            0x03cUL
#define SMMU_CB_TLBIASID         0x610UL
#define SMMU_CB_TLBSYNC          0x7f0UL
#define SMMU_CB_TLBSTATUS        0x7f4UL
#define SMMU_SCTLR_ON            (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS         (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2_VALUE          (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0_VALUE         0xf404ff44U
#define SMMU_FSR_ALL             0xc00001feU
#define SMMU_PTE                 (3ULL | 1ULL << 6 | 2ULL << 8 | 1ULL << 10 | 1ULL << 11)

#define M_CMD_DONE               (1u << 0)
#define M_CMD_CANCEL             (1u << 4)
#define M_CMD_ABORT              (1u << 5)
#define M_FIFO_IRQS              ((1u << 0) | (1u << 26) | (1u << 27) | (1u << 30))
#define M_ERRORS                 ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29))
#define SPI_FULL_DUPLEX          (3u << 27)

#define ONYX_PIN_MISO            16
#define ONYX_PIN_MOSI            17
#define ONYX_PIN_CLK             18
#define ONYX_PIN_CS              19
#define ONYX_PIN_IRQ             78
#define ONYX_PULL_NONE           0U
#define ONYX_PULL_UP             3U

/* NT38771 addresses verified from stock Xiaomi nt38771_touch.ko:
 *   nvt_ts_check_chip_ver_trim_loop(): CHIP_VER_TRIM=0x3f004, SWRST_N8=0x3f0fe
 *   check_address() / nvt_get_fw_info(): EVENT_BUF=0x31400, FW_INFO=+0x78
 *   nvt_set_extend_custom_cmd(): EVENT_BUF|0x50 = 0x31450 (cmd 0x15 = report_coordinate) */
#define ONYX_NVT_EVENT           0x031400U
#define ONYX_NVT_HOST_POLL       0x031450U
#define ONYX_NVT_HOST_CMD        ONYX_NVT_HOST_POLL
#define ONYX_NVT_HOST_POLL_BYTES 40U
#define ONYX_NVT_THP_BUF         0x031500U
#define ONYX_NVT_THP_HDR         64U
#define ONYX_NVT_THP_X           18U
#define ONYX_NVT_THP_Y           39U
#define ONYX_NVT_THP_FRAME_BYTES (ONYX_NVT_THP_HDR + ONYX_NVT_THP_X * ONYX_NVT_THP_Y * 2U)
#define ONYX_NVT_POLL_INFO       0x025b40U
#define ONYX_NVT_FW_INFO         0x031478U
#define ONYX_NVT_FW_INFO_BYTES   40U
#define ONYX_NVT_FW_CRC_STAT     0x031460U
#define ONYX_NVT_CHIP_TRIM       0x03f004U
#define ONYX_NVT_BOOT_READY      0x03f102U
#define ONYX_NVT_BLD_ILM_SADDR   0x03f7b4U
#define ONYX_NVT_BLD_ILM_LEN     0x03f7b8U
#define ONYX_NVT_BLD_ILM_CRC     0x03f7bcU
#define ONYX_NVT_BLD_DLM_SADDR   0x03fb84U
#define ONYX_NVT_BLD_DLM_LEN     0x03fb88U
#define ONYX_NVT_BLD_DLM_CRC     0x03fb8cU
#define ONYX_NVT_SWRST_N8        0x03f0feU
#define ONYX_NVT_RST_IDLE        0xaaU
#define ONYX_NVT_RST_BOOT        0x69U
#define ONYX_NVT_SRAM_CHUNK      3072U
/* Novatek's 65-byte point packet plus its command byte at index zero. */
#define ONYX_NVT_REPORT          66
#define ONYX_NVT_GPI_MAX         4096U
#define ONYX_NVT_MAX_TOUCHES     10
#define ONYX_TOUCH_BRIDGE_MAGIC  0x48544354U /* "TCTH" */

/*
 * The XNU core cannot safely access Onyx's Trusted-Touch-owned QUP engine.
 * The resident loader runs on the boot CPU while XNU runs on bootcpu=7 and
 * can use Qualcomm's own UEFI SPI driver.  This cache-line-separated mailbox
 * is the only data shared between them; XNU never calls into UEFI and never
 * maps the protected serial engine in bridge mode.
 */
struct onyx_touch_bridge {
	uint32_t magic;
	uint32_t version;
	volatile uint32_t sequence;
	volatile int32_t status;
	uint32_t report_length;
	uint32_t reserved[11];
	uint8_t report[ONYX_NVT_REPORT];
} __attribute__((aligned(128)));

static vm_offset_t onyx_tlmm, onyx_gcc, onyx_se, onyx_gpi;
static vm_offset_t onyx_tlmm_fast;
static bool onyx_posted_active;
static bool onyx_coord_enabled = false;
static bool onyx_coord_live = false;
static uint32_t onyx_fifo_depth, onyx_se_source_hz, onyx_se_clock_select;
struct onyx_gpi_state {
	vm_offset_t smmu, global1, context, tables, pool;
	uint32_t match, context_number, old_smr, old_s2cr, old_sctlr;
	uint32_t page, pages, tx_wp, rx_wp, event_rp, event_wp;
	bool smmu_on, event_on, channels_on, transfer_failed;
};
struct onyx_gpi_tre {
	uint32_t dword[4];
};
static struct onyx_gpi_state onyx_gpi_state;
/*
 * GPI uses a 4 KiB TX area in the coherent pool.  Keep these outside the
 * kernel thread stack; a host-poll transaction is larger than a point report.
 * There is a single deferred Onyx touch thread, so no transfer lock is needed.
 */
static uint8_t onyx_nvt_gpi_tx[ONYX_NVT_GPI_MAX];
static uint8_t onyx_nvt_gpi_rx[ONYX_NVT_GPI_MAX];
static struct {
	bool down, seen;
	uint8_t miss;
	uint32_t x, y;
	uint32_t fx, fy;
} onyx_contact[ONYX_NVT_MAX_TOUCHES];

static bool (*onyx_spi_transfer)(const uint8_t *tx, uint8_t *rx, uint32_t length);
static uint32_t onyx_max_x = 1280, onyx_max_y = 2772;
static uint32_t onyx_touch_dump;

static void onyx_touch_report(const uint8_t *report, uint64_t before, uint64_t looked,
    uint64_t read_at, uint32_t *touches_seen);
static bool onyx_clocks_on(void);
static bool onyx_nvt_read(uint32_t address, uint8_t *data, uint32_t length);

static void
onyx_touch_bridge_run(uint64_t bridge_pa)
{
	volatile struct onyx_touch_bridge *bridge;
	uint32_t sequence = 0, touches = 0;
	uint8_t report[ONYX_NVT_REPORT];

	bridge = (volatile struct onyx_touch_bridge *)ml_io_map((vm_offset_t)bridge_pa,
	    sizeof(*bridge));
	if (bridge == NULL || bridge->magic != ONYX_TOUCH_BRIDGE_MAGIC ||
	    bridge->version != 1 || bridge->report_length != ONYX_NVT_REPORT) {
		printf("onyx-touch: loader bridge unavailable at %#llx\n", bridge_pa);
		return;
	}
	printf("onyx-touch: loader SPI bridge ready at %#llx\n", bridge_pa);
	for (;;) {
		uint32_t next = bridge->sequence;

		if (next != sequence) {
			/* The loader publishes sequence last after cleaning the report. */
			__asm__ volatile ("dmb sy" ::: "memory");
			memcpy(report, (const void *)(uintptr_t)bridge->report, sizeof(report));
			sequence = next;
			onyx_touch_report(report, 0, 0, 0, &touches);
		}
		delay_for_interval(4000, NSEC_PER_USEC);
	}
}

static inline uint32_t
onyx_touch_rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
onyx_touch_wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
onyx_touch_clean(vm_offset_t start, vm_size_t length)
{
	for (vm_offset_t line = start & ~63ULL; line < start + length; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * GPI's DMA addresses are translated by the application-processor SMMU as
 * stream 0xb6 on Tuna.  Before taking a context, record whether firmware left
 * that stream translated, bypassed, faulting, or unmatched.  This is strictly
 * read-only: choosing a free match/context safely is a later diagnostic.
 */
static void
onyx_smmu_probe(void)
{
	vm_offset_t smmu = ml_io_map(ONYX_APPS_SMMU_PHYS, 0x2000);
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts, page, pages;
	uint32_t covering = UINT32_MAX, free_match = UINT32_MAX, free_context;

	if (!smmu) {
		printf("onyx-touch: cannot map apps SMMU\n");
		return;
	}
	scr0 = onyx_touch_rd(smmu + SMMU_SCR0);
	idr0 = onyx_touch_rd(smmu + SMMU_IDR0);
	idr1 = onyx_touch_rd(smmu + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	page = idr1 >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (idr1 >> 28 & 7);
	printf("onyx-touch: apps SMMU scr0 %#x idr0 %#x idr1 %#x; %u matches %u contexts, page %#x pages %u, global fault %#x stream %#x\n",
	    scr0, idr0, idr1, matches, contexts, page, pages,
	    onyx_touch_rd(smmu + SMMU_SGFSR), onyx_touch_rd(smmu + SMMU_SGFSYNR1));
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = onyx_touch_rd(smmu + SMMU_SMR(n));
		uint32_t s2cr = onyx_touch_rd(smmu + SMMU_S2CR(n));

		if (!(smr >> 31)) {
			if (free_match == UINT32_MAX) {
				free_match = n;
			}
			continue;
		}
		used[s2cr & 0xff] = true;
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;
		if (((stream ^ ONYX_GPI_STREAM) & ~mask) == 0) {
			covering = n;
			printf("onyx-touch: apps SMMU match %u covers GPI stream %#x: smr %#x stream %#x mask %#x s2cr %#x type %u context %u\n",
			    n, ONYX_GPI_STREAM, smr, stream, mask, s2cr, s2cr >> 16 & 3, s2cr & 0xff);
		}
	}
	for (free_context = 0; free_context < contexts && used[free_context]; free_context++) {
	}
	printf("onyx-touch: apps SMMU GPI stream %s; first free match %u context %u\n",
	    covering == UINT32_MAX ? "is unmatched" : "has a covering match",
	    free_match, free_context);
	if (covering != UINT32_MAX) {
		uint32_t s2cr = onyx_touch_rd(smmu + SMMU_S2CR(covering));
		uint32_t context = s2cr & 0xff;
		if ((s2cr >> 16 & 3) == 0 && context < contexts) {
			vm_offset_t cb = ml_io_map(ONYX_APPS_SMMU_PHYS +
			    (vm_offset_t)(pages + context) * page, 0x1000);

			if (cb) {
				printf("onyx-touch: apps SMMU context %u sctlr %#x ttbr0 %08x:%08x fsr %#x far %08x:%08x fsynr0 %#x\n",
				    context, onyx_touch_rd(cb + SMMU_CB_SCTLR),
				    onyx_touch_rd(cb + SMMU_CB_TTBR0 + 4), onyx_touch_rd(cb + SMMU_CB_TTBR0),
				    onyx_touch_rd(cb + SMMU_CB_FSR), onyx_touch_rd(cb + SMMU_CB_FAR + 4),
				    onyx_touch_rd(cb + SMMU_CB_FAR), onyx_touch_rd(cb + SMMU_CB_FSYNR0));
			}
		}
	}
}

/*
 * Give GPI stream 0xb6 a small, explicitly bounded IOVA view.  Android
 * reserves every address except 0x00100000..0x001fffff for this device; the
 * ring/data pool is deliberately placed inside that aperture.  Nothing is
 * submitted to SE4 here: this only prepares the translation required by the
 * vendor GPI channel allocator.
 */
static bool
onyx_smmu_prepare_gpi(void)
{
	struct onyx_gpi_state *state = &onyx_gpi_state;
	bool used[256] = { false };
	uint32_t idr0, idr1, matches, contexts;
	uint64_t *root, *second, *third, root_pa;

	state->smmu = ml_io_map(ONYX_APPS_SMMU_PHYS, 0x2000);
	if (!state->smmu) {
		printf("onyx-touch: cannot map apps SMMU for GPI\n");
		return false;
	}
	idr0 = onyx_touch_rd(state->smmu + SMMU_IDR0);
	idr1 = onyx_touch_rd(state->smmu + SMMU_IDR1);
	if (onyx_touch_rd(state->smmu + SMMU_SCR0) & (1u << 3)) {
		printf("onyx-touch: apps SMMU uses 16-bit stream IDs; GPI setup is not implemented\n");
		return false;
	}
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	state->page = idr1 >> 31 ? 0x10000 : 0x1000;
	state->pages = 2u << (idr1 >> 28 & 7);
	/* CBAR/CBA2R reside in GR1, one hardware register page after GR0.
	 * Writing their offsets against GR0 corrupts global/stream registers. */
	state->global1 = ml_io_map(ONYX_APPS_SMMU_PHYS + state->page, 0x1000);
	if (!state->global1) {
		printf("onyx-touch: cannot map apps SMMU GR1\n");
		return false;
	}
	state->match = UINT32_MAX;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = onyx_touch_rd(state->smmu + SMMU_SMR(n));
		uint32_t s2cr = onyx_touch_rd(state->smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((((smr & 0x7fff) ^ ONYX_GPI_STREAM) & ~(smr >> 16 & 0x7fff)) == 0) {
				printf("onyx-touch: apps SMMU already owns GPI stream %#x (match %u)\n", ONYX_GPI_STREAM, n);
				return false;
			}
		} else if (state->match == UINT32_MAX) {
			state->match = n;
			state->old_smr = smr;
			state->old_s2cr = s2cr;
		}
	}
	for (state->context_number = 0; state->context_number < contexts && used[state->context_number]; state->context_number++) {
	}
	if (state->match == UINT32_MAX || state->context_number >= contexts) {
		printf("onyx-touch: no free apps SMMU match/context for GPI\n");
		return false;
	}
	state->context = ml_io_map(ONYX_APPS_SMMU_PHYS +
	    (vm_offset_t)(state->pages + state->context_number) * state->page, 0x1000);
	if (!state->context || (state->old_sctlr = onyx_touch_rd(state->context + SMMU_CB_SCTLR)) & 1) {
		printf("onyx-touch: apps SMMU context %u is unavailable\n", state->context_number);
		return false;
	}
	if (kmem_alloc(kernel_map, &state->tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc_contig(kernel_map, &state->pool, ONYX_GPI_POOL_BYTES, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("onyx-touch: cannot allocate GPI SMMU tables/rings\n");
		return false;
	}
	root = (uint64_t *)state->tables;
	second = (uint64_t *)(state->tables + 4096);
	third = (uint64_t *)(state->tables + 8192);
	root[ONYX_GPI_IOVA >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[ONYX_GPI_IOVA >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (uint32_t offset = 0; offset < ONYX_GPI_POOL_BYTES; offset += 4096) {
		third[((ONYX_GPI_IOVA + offset) >> 12) & 0x1ff] = kvtophys(state->pool + offset) | SMMU_PTE;
	}
	/* TCR2.PASIZE=1 permits 36-bit physical output addresses.  Validate
	 * all table/data pages before enabling translation or submitting DMA. */
	for (unsigned level = 0; level < 3; level++) {
		uint64_t pa = kvtophys(state->tables + level * 4096);
		if ((pa & 4095) || pa >= (1ULL << 36)) {
			printf("onyx-touch: SMMU table %u PA %#llx exceeds configured geometry\n", level, pa);
			return false;
		}
	}
	for (uint32_t offset = 0; offset < ONYX_GPI_POOL_BYTES; offset += 4096) {
		uint64_t pa = kvtophys(state->pool + offset);
		uint64_t descriptor = third[((ONYX_GPI_IOVA + offset) >> 12) & 0x1ff];
		if ((pa & 4095) || pa >= (1ULL << 36) ||
		    descriptor != (pa | SMMU_PTE)) {
			printf("onyx-touch: DMA map invalid IOVA %#llx PA %#llx PTE %#llx\n",
			    ONYX_GPI_IOVA + offset, pa, descriptor);
			return false;
		}
	}
	printf("onyx-touch: DMA map validated: IOVA %#llx length %#x pool PA %#llx tables PA %#llx\n",
	    ONYX_GPI_IOVA, ONYX_GPI_POOL_BYTES, kvtophys(state->pool), kvtophys(state->tables));
	onyx_touch_clean(state->tables, 3 * 4096);
	onyx_touch_clean(state->pool, ONYX_GPI_POOL_BYTES);
	root_pa = kvtophys(state->tables) | (uint64_t)state->context_number << 48;
	onyx_touch_wr(state->context + SMMU_CB_SCTLR, 0);
	onyx_touch_wr(state->global1 + SMMU_CBA2R(state->context_number), 1);
	onyx_touch_wr(state->global1 + SMMU_CBAR(state->context_number), 1u << 16 | 3u << 8 | 0xfu << 12);
	onyx_touch_wr(state->context + SMMU_CB_TCR2, SMMU_TCR2_VALUE);
	onyx_touch_wr(state->context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	onyx_touch_wr(state->context + SMMU_CB_TTBR0, (uint32_t)root_pa);
	onyx_touch_wr(state->context + SMMU_CB_TTBR0 + 4, (uint32_t)(root_pa >> 32));
	onyx_touch_wr(state->context + SMMU_CB_TTBR1, 0);
	onyx_touch_wr(state->context + SMMU_CB_TTBR1 + 4, 0);
	onyx_touch_wr(state->context + SMMU_CB_MAIR0, SMMU_MAIR0_VALUE);
	onyx_touch_wr(state->context + SMMU_CB_MAIR1, 0);
	onyx_touch_wr(state->context + SMMU_CB_FSR, SMMU_FSR_ALL);
	onyx_touch_wr(state->context + SMMU_CB_TLBIASID, state->context_number);
	onyx_touch_wr(state->context + SMMU_CB_TLBSYNC, 1);
	for (unsigned i = 0; i < 100 && (onyx_touch_rd(state->context + SMMU_CB_TLBSTATUS) & 1); i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (onyx_touch_rd(state->context + SMMU_CB_TLBSTATUS) & 1) {
		printf("onyx-touch: apps SMMU TLB sync timed out\n");
		return false;
	}
	onyx_touch_wr(state->context + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	onyx_touch_wr(state->smmu + SMMU_S2CR(state->match), state->context_number);
	onyx_touch_wr(state->smmu + SMMU_SMR(state->match), 1u << 31 | ONYX_GPI_STREAM);
	if (onyx_touch_rd(state->smmu + SMMU_SMR(state->match)) != (1u << 31 | ONYX_GPI_STREAM)) {
		printf("onyx-touch: apps SMMU refused GPI stream mapping\n");
		return false;
	}
	state->smmu_on = true;
	printf("onyx-touch: GPI stream %#x mapped at IOVA %#llx (match %u context %u)\n",
	    ONYX_GPI_STREAM, ONYX_GPI_IOVA, state->match, state->context_number);
	return true;
}

static bool
onyx_gpi_wait(vm_offset_t context, uint32_t expected)
{
	for (unsigned i = 0; i < 2000; i++) {
		if (GPI_CONTEXT_STATE(onyx_touch_rd(context)) == expected) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return false;
}

static bool
onyx_gpi_prepare(void)
{
	struct onyx_gpi_state *state = &onyx_gpi_state;
	vm_offset_t event, channel;
	uint64_t event_iova = ONYX_GPI_IOVA + ONYX_GPI_EVENT_OFF;

	if (!onyx_smmu_prepare_gpi()) {
		return false;
	}
	onyx_gpi = ml_io_map(ONYX_GPI1_PHYS, ONYX_GPI_SIZE);
	if (!onyx_gpi) {
		printf("onyx-touch: cannot map QUP1 GPI for DMA\n");
		return false;
	}
	/* The vendor driver allocates first, then programs each context. */
	event = onyx_gpi + GPI_EV_CONTEXT;
	printf("onyx-touch: allocating GPII %u event ring: command PA %#lx context PA %#lx\n",
	    (unsigned)ONYX_GPII, (unsigned long)(ONYX_GPI1_PHYS + GPI_EV_CMD),
	    (unsigned long)(ONYX_GPI1_PHYS + GPI_EV_CONTEXT));
	onyx_touch_wr(onyx_gpi + GPI_EV_CMD, GPI_EV_CMD_VALUE(GPI_EV_ALLOCATE));
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("onyx-touch: GPI event allocate command returned\n");
	if (!onyx_gpi_wait(event, 1)) {
		printf("onyx-touch: GPI event-ring allocation timed out (ctx %#x err %#x)\n",
		    onyx_touch_rd(event), onyx_touch_rd(onyx_gpi + GPI_ERROR_LOG));
		return false;
	}
	onyx_touch_wr(event, GPI_EVENT_CONFIG(ONYX_GPI_TRE_BYTES));
	onyx_touch_wr(event + 4, ONYX_GPI_EVENT_LEN);
	onyx_touch_wr(event + 8, (uint32_t)event_iova);
	onyx_touch_wr(event + 12, (uint32_t)(event_iova >> 32));
	/* Match the stock event-ring context, including disabling stale MSI
	 * and read-pointer writeback addresses left by earlier firmware users. */
	onyx_touch_wr(event + 0x20, 0);
	onyx_touch_wr(event + 0x28, 0);
	onyx_touch_wr(event + 0x2c, 0);
	onyx_touch_wr(event + 0x30, 0);
	onyx_touch_wr(event + 0x34, 0);
	onyx_touch_wr(onyx_gpi + GPI_EV_DOORBELL + 4, (uint32_t)(event_iova >> 32));
	onyx_touch_wr(onyx_gpi + GPI_EV_DOORBELL, (uint32_t)(event_iova + ONYX_GPI_EVENT_LEN - ONYX_GPI_TRE_BYTES));
	state->event_rp = 0;
	state->event_wp = ONYX_GPI_EVENT_LEN - ONYX_GPI_TRE_BYTES;
	state->event_on = true;
	printf("onyx-touch: GPI event ring configured\n");
	for (unsigned ch = 0; ch < 2; ch++) {
		uint64_t iova = ONYX_GPI_IOVA + (ch == 0 ? ONYX_GPI_TX_OFF : ONYX_GPI_RX_OFF);
		uint32_t direction = ch == 0 ? 1 : 0;

		channel = onyx_gpi + GPI_CH_CONTEXT(ch);
		printf("onyx-touch: paired-v2 allocating channel %u at PA %#lx\n",
		    ch, (unsigned long)(ONYX_GPI1_PHYS + GPI_CH_CONTEXT(ch)));
		onyx_touch_wr(onyx_gpi + GPI_CH_CMD, GPI_CH_CMD_VALUE(GPI_CH_ALLOCATE, ch));
		__asm__ volatile ("dsb sy" ::: "memory");
		printf("onyx-touch: paired-v2 channel %u allocate command returned\n", ch);
		if (!onyx_gpi_wait(channel, 1)) {
			printf("onyx-touch: GPI channel %u allocation timed out (ctx %#x err %#x)\n",
			    ch, onyx_touch_rd(channel), onyx_touch_rd(onyx_gpi + GPI_ERROR_LOG));
			return false;
		}
		onyx_touch_wr(channel, GPI_CONTEXT_CONFIG(ONYX_GPI_TRE_BYTES, 0, direction, 2));
		onyx_touch_wr(channel + 4, ONYX_GPI_RING_LEN);
		onyx_touch_wr(channel + 8, (uint32_t)iova);
		onyx_touch_wr(channel + 12, (uint32_t)(iova >> 32));
		onyx_touch_wr(onyx_gpi + GPI_CH_DOORBELL(ch) + 4, (uint32_t)(iova >> 32));
		onyx_touch_wr(onyx_gpi + GPI_CH_SCRATCH(ch, 0), (!ch << 16) | 1u << 4 | 4u);
		onyx_touch_wr(onyx_gpi + GPI_CH_SCRATCH(ch, 1), 0);
		onyx_touch_wr(onyx_gpi + GPI_CH_SCRATCH(ch, 2), 0);
		onyx_touch_wr(onyx_gpi + GPI_CH_SCRATCH(ch, 3), 0);
		onyx_touch_wr(onyx_gpi + GPI_CH_QOS(ch), 1);
		printf("onyx-touch: paired-v2 channel %u configured\n", ch);
	}
	/* TX scratch names RX as its paired channel.  Allocate and configure
	 * both contexts before starting either, as the stock client does. */
	for (unsigned ch = 0; ch < 2; ch++) {
		channel = onyx_gpi + GPI_CH_CONTEXT(ch);
		printf("onyx-touch: paired-v2 starting channel %u\n", ch);
		__asm__ volatile ("dsb sy" ::: "memory");
		onyx_touch_wr(onyx_gpi + GPI_CH_CMD, GPI_CH_CMD_VALUE(GPI_CH_START, ch));
		__asm__ volatile ("dsb sy" ::: "memory");
		printf("onyx-touch: paired-v2 channel %u start command returned\n", ch);
		if (!onyx_gpi_wait(channel, 2)) {
			printf("onyx-touch: GPI channel %u start timed out (ctx %#x err %#x)\n",
			    ch, onyx_touch_rd(channel), onyx_touch_rd(onyx_gpi + GPI_ERROR_LOG));
			return false;
		}
	}
	state->channels_on = true;
	printf("onyx-touch: GPI event/TX/RX rings are active\n");
	return true;
}

/* Match qcom-geni-se.c's geni_se_select_gpi_mode() for the GPI-only SE4. */
static void
onyx_geni_select_gpi_mode(void)
{
	uint32_t irq;

	/* Clear stale FIFO/DMA state before handing SE4 to the GPI engine. */
	onyx_touch_wr(SE_GSI_EVENT_EN(onyx_se), 0);
	onyx_touch_wr(GENI_M_IRQ_CLEAR(onyx_se), 0xffffffff);
	onyx_touch_wr(GENI_S_IRQ_CLEAR(onyx_se), 0xffffffff);
	onyx_touch_wr(SE_DMA_TX_IRQ_CLR(onyx_se), 0xffffffff);
	onyx_touch_wr(SE_DMA_RX_IRQ_CLR(onyx_se), 0xffffffff);
	onyx_touch_wr(SE_IRQ_EN(onyx_se), 0);
	irq = onyx_touch_rd(GENI_M_IRQ_EN(onyx_se)) & ~M_FIFO_IRQS;
	onyx_touch_wr(GENI_M_IRQ_EN(onyx_se), irq);
	onyx_touch_wr(GENI_DMA_MODE_EN(onyx_se), 1);
	onyx_touch_wr(SE_GSI_EVENT_EN(onyx_se),
	    onyx_touch_rd(SE_GSI_EVENT_EN(onyx_se)) | 0xf);
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("onyx-touch: SE4 GPI mode dma %#x gsi-events %#x m-irq %#x\n",
	    onyx_touch_rd(GENI_DMA_MODE_EN(onyx_se)), onyx_touch_rd(SE_GSI_EVENT_EN(onyx_se)),
	    onyx_touch_rd(GENI_M_IRQ_EN(onyx_se)));
}

/*
 * The GPI rings are producer/consumer queues.  We use a synchronous, single
 * transfer-at-a-time client here: it is intentionally conservative while the
 * first native touch driver is being brought up.  The ring cursors still wrap
 * correctly, so ordinary polling cannot exhaust a queue.
 */
static uint32_t
onyx_gpi_advance(uint32_t cursor, uint32_t amount, uint32_t length)
{
	cursor += amount;
	return cursor >= length ? cursor - length : cursor;
}

static void
onyx_gpi_put_tre(struct onyx_gpi_tre *ring, uint32_t *cursor,
    const struct onyx_gpi_tre *tre)
{
	ring[*cursor / ONYX_GPI_TRE_BYTES] = *tre;
	*cursor = onyx_gpi_advance(*cursor, ONYX_GPI_TRE_BYTES, ONYX_GPI_RING_LEN);
}

static bool
onyx_gpi_reap_event(struct onyx_gpi_state *state, uint32_t *events)
{
	struct onyx_gpi_tre *event_ring = (struct onyx_gpi_tre *)(state->pool + ONYX_GPI_EVENT_OFF);
	uint32_t hardware_rp = onyx_touch_rd(onyx_gpi + GPI_EV_CONTEXT + 0x10);
	uint32_t base = (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_EVENT_OFF);
	unsigned budget = ONYX_GPI_EVENT_LEN / ONYX_GPI_TRE_BYTES;

	while (hardware_rp != base + state->event_rp) {
		/* A bad DMA pointer must not trap this thread in a non-terminating
		 * loop: the transfer deadline is checked by our caller. */
		if (hardware_rp < base || hardware_rp >= base + ONYX_GPI_EVENT_LEN ||
		    (hardware_rp - base) % ONYX_GPI_TRE_BYTES != 0 || budget-- == 0) {
			printf("onyx-touch: invalid GPI event cursor %#x (base %#x software %#x)\n",
			    hardware_rp, base, state->event_rp);
			state->transfer_failed = true;
			return false;
		}
		struct onyx_gpi_tre *event = &event_ring[state->event_rp / ONYX_GPI_TRE_BYTES];
		/* The ring is ordinary cached kernel RAM.  DMA owns these entries
		 * until the producer advances; invalidate before decoding them. */
		onyx_touch_clean((vm_offset_t)event, sizeof(*event));
		uint32_t type = event->dword[3] >> 16 & 0xff;

		if (type == ONYX_GPI_EVENT_COMPLETE) {
			(*events)++;
		} else {
			printf("onyx-touch: GPI event type %#x (%08x %08x %08x %08x)\n", type,
			    event->dword[0], event->dword[1], event->dword[2], event->dword[3]);
			state->transfer_failed = true;
			return false;
		}
		state->event_rp = onyx_gpi_advance(state->event_rp, ONYX_GPI_TRE_BYTES, ONYX_GPI_EVENT_LEN);
		state->event_wp = onyx_gpi_advance(state->event_wp, ONYX_GPI_TRE_BYTES, ONYX_GPI_EVENT_LEN);
		/* Returning an event slot to GPI is done through the event doorbell. */
		onyx_touch_wr(onyx_gpi + GPI_EV_DOORBELL,
		    (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_EVENT_OFF + state->event_wp));
		hardware_rp = onyx_touch_rd(onyx_gpi + GPI_EV_CONTEXT + 0x10);
	}
	return *events != 0;
}

static bool
onyx_gpi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	struct onyx_gpi_state *state = &onyx_gpi_state;
	struct onyx_gpi_tre config = { { 0 } }, go = { { 0 } }, dma = { { 0 } };
	struct onyx_gpi_tre *tx_ring, *rx_ring;
	uint8_t *tx_data, *rx_data;
	uint32_t divider, events = 0, required = 1, spi_hz = ONYX_NVT_SPI_HZ;
	uint64_t deadline;

	/* ONYX_GPI_TX_DATA_OFF..ONYX_GPI_RX_DATA_OFF is the 4 KiB TX aperture. */
	if (!state->channels_on || state->transfer_failed || length == 0 || length > ONYX_NVT_GPI_MAX) {
		return false;
	}
	tx_ring = (struct onyx_gpi_tre *)(state->pool + ONYX_GPI_TX_OFF);
	rx_ring = (struct onyx_gpi_tre *)(state->pool + ONYX_GPI_RX_OFF);
	tx_data = (uint8_t *)(state->pool + ONYX_GPI_TX_DATA_OFF);
	rx_data = (uint8_t *)(state->pool + ONYX_GPI_RX_DATA_OFF);
	memcpy(tx_data, tx, length);
	memset(rx_data, 0, length);
	/* Cache SPI clock divider once (Novatek FDT caps SPI at 19.2 MHz). */
	static uint32_t cached_divider = 0;
	if (cached_divider == 0) {
		PE_parse_boot_argn("onyx_touch_spi_hz", &spi_hz, sizeof(spi_hz));
		if (spi_hz < 100000 || spi_hz > ONYX_NVT_SPI_HZ || onyx_se_source_hz == 0) {
			printf("onyx-touch: invalid SPI clock request %u source %u\n", spi_hz, onyx_se_source_hz);
			return false;
		}
		cached_divider = (onyx_se_source_hz + spi_hz - 1) / spi_hz;
	}
	divider = cached_divider;
	if (divider > 4095) {
		printf("onyx-touch: SPI divider %u exceeds hardware field\n", divider);
		return false;
	}
	if (divider == 0) {
		divider = 1;
	}
	/* CONFIG0: 8-bit words, both packing engines enabled, mode 0, CS0. */
	config.dword[0] = 3u << 24 | 4u;
	config.dword[2] = (onyx_se_clock_select & 7u) << 16 | divider;
	config.dword[3] = 2u << 20 | 2u << 16 | 1u;
	/* GO, then a TX DMA TRE.  FULL_DUPLEX additionally links the RX channel. */
	go.dword[0] = rx ? ONYX_GPI_FULL_DUPLEX : ONYX_GPI_TX_ONLY;
	go.dword[2] = rx ? length : 0;
	go.dword[3] = 2u << 20 | (rx ? 1u << 11 : 0) | 1u;
	dma.dword[0] = (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_TX_DATA_OFF);
	dma.dword[2] = length;
	dma.dword[3] = 1u << 20 | 1u << 9;
	if (rx) {
		struct onyx_gpi_tre rxdma = { { 0 } };
		rxdma.dword[0] = (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_RX_DATA_OFF);
		rxdma.dword[2] = length;
		rxdma.dword[3] = 1u << 20 | 1u << 9;
		onyx_gpi_put_tre(rx_ring, &state->rx_wp, &rxdma);
		required = 2;
	}
	onyx_gpi_put_tre(tx_ring, &state->tx_wp, &config);
	onyx_gpi_put_tre(tx_ring, &state->tx_wp, &go);
	onyx_gpi_put_tre(tx_ring, &state->tx_wp, &dma);
	onyx_touch_clean(state->pool + ONYX_GPI_TX_OFF, ONYX_GPI_RING_LEN);
	if (rx) {
		onyx_touch_clean((vm_offset_t)rx_data, length);
		onyx_touch_clean(state->pool + ONYX_GPI_RX_OFF, ONYX_GPI_RING_LEN);
	}
	onyx_touch_clean((vm_offset_t)tx_data, length);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (rx) {
		onyx_touch_wr(onyx_gpi + GPI_CH_DOORBELL(1),
		    (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_RX_OFF + state->rx_wp));
	}
	onyx_touch_wr(onyx_gpi + GPI_CH_DOORBELL(0),
	    (uint32_t)(ONYX_GPI_IOVA + ONYX_GPI_TX_OFF + state->tx_wp));
	__asm__ volatile ("dsb sy" ::: "memory");
	{
		static bool first_xfer;

		if (!first_xfer) {
			first_xfer = true;
			printf("onyx-touch: first GPI SPI transfer (%u bytes, rx %u, SMMU cb %u)\n",
			    length, rx != NULL, state->context_number);
		}
	}
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	unsigned spin = 0;
	while (mach_absolute_time() < deadline) {
		uint32_t fault = onyx_touch_rd(state->context + SMMU_CB_FSR);
		if (fault & SMMU_FSR_ALL) {
			printf("onyx-touch: DMA translation fault FSR %#x FAR %08x:%08x syndrome %#x; transfer stopped\n",
			    fault, onyx_touch_rd(state->context + SMMU_CB_FAR + 4),
			    onyx_touch_rd(state->context + SMMU_CB_FAR),
			    onyx_touch_rd(state->context + SMMU_CB_FSYNR0));
			state->transfer_failed = true;
			return false;
		}
		if (onyx_gpi_reap_event(state, &events) && events >= required) {
			if (rx) {
				onyx_touch_clean((vm_offset_t)rx_data, length);
				memcpy(rx, rx_data, length);
			}
			return true;
		}
		if (state->transfer_failed) {
			printf("onyx-touch: transport disabled after invalid completion; no retry\n");
			return false;
		}
		if (spin++ < 64) {
			__asm__ volatile ("yield");
		} else {
			delay_for_interval(20, NSEC_PER_USEC);
		}
	}
	printf("onyx-touch: GPI SPI transfer timed out (events %u/%u, tx-rp %#x rx-rp %#x err %#x)\n",
	    events, required, onyx_touch_rd(onyx_gpi + GPI_CH_CONTEXT(0) + 0x10),
	    onyx_touch_rd(onyx_gpi + GPI_CH_CONTEXT(1) + 0x10),
	    onyx_touch_rd(onyx_gpi + GPI_ERROR_LOG));
	state->transfer_failed = true;
	return false;
}

static void
onyx_gpi_probe(void)
{
	if (!onyx_gcc) {
		onyx_gcc = ml_io_map(ONYX_GCC_PHYS, ONYX_GCC_SIZE);
	}
	if (!onyx_gcc || !onyx_clocks_on()) {
		printf("onyx-touch: QUP clocks unavailable before GPI probe\n");
		return;
	}
	onyx_gpi = ml_io_map(ONYX_GPI1_PHYS, ONYX_GPI_SIZE);
	if (!onyx_gpi) {
		printf("onyx-touch: cannot map QUP1 GPI\n");
		return;
	}
	onyx_smmu_probe();
	printf("onyx-touch: GPII0 read-only state at %#lx\n", (unsigned long)onyx_gpi);
	for (unsigned channel = 0; channel < 2; channel++) {
		vm_offset_t context = onyx_gpi + GPI_CH_CONTEXT(channel);

		printf("onyx-touch: GPI ch%u ctx %#x len %#x base %08x:%08x rp %08x:%08x wp %08x:%08x db %08x:%08x\n",
		    channel, onyx_touch_rd(context), onyx_touch_rd(context + 4),
		    onyx_touch_rd(context + 12), onyx_touch_rd(context + 8),
		    onyx_touch_rd(context + 20), onyx_touch_rd(context + 16),
		    onyx_touch_rd(context + 28), onyx_touch_rd(context + 24),
		    onyx_touch_rd(onyx_gpi + GPI_CH_DOORBELL(channel) + 4),
		    onyx_touch_rd(onyx_gpi + GPI_CH_DOORBELL(channel)));
		printf("onyx-touch: GPI ch%u scratch %08x %08x %08x %08x\n", channel,
		    onyx_touch_rd(onyx_gpi + GPI_CH_SCRATCH(channel, 0)),
		    onyx_touch_rd(onyx_gpi + GPI_CH_SCRATCH(channel, 1)),
		    onyx_touch_rd(onyx_gpi + GPI_CH_SCRATCH(channel, 2)),
		    onyx_touch_rd(onyx_gpi + GPI_CH_SCRATCH(channel, 3)));
	}
	vm_offset_t event = onyx_gpi + GPI_EV_CONTEXT;
	printf("onyx-touch: GPI event ctx %#x len %#x base %08x:%08x rp %08x:%08x wp %08x:%08x db %08x:%08x\n",
	    onyx_touch_rd(event), onyx_touch_rd(event + 4),
	    onyx_touch_rd(event + 12), onyx_touch_rd(event + 8),
	    onyx_touch_rd(event + 20), onyx_touch_rd(event + 16),
	    onyx_touch_rd(event + 28), onyx_touch_rd(event + 24),
	    onyx_touch_rd(onyx_gpi + GPI_EV_DOORBELL + 4), onyx_touch_rd(onyx_gpi + GPI_EV_DOORBELL));
	printf("onyx-touch: GPI commands ch %#x ev %#x; irq type %#x mask %#x ch %#x ev %#x ieob %#x global %#x gpii %#x error %#x\n",
	    onyx_touch_rd(onyx_gpi + GPI_CH_CMD), onyx_touch_rd(onyx_gpi + GPI_EV_CMD),
	    onyx_touch_rd(onyx_gpi + GPI_IRQ_TYPE), onyx_touch_rd(onyx_gpi + GPI_IRQ_MASK),
	    onyx_touch_rd(onyx_gpi + GPI_CH_IRQ), onyx_touch_rd(onyx_gpi + GPI_EV_IRQ),
	    onyx_touch_rd(onyx_gpi + GPI_IEOB_IRQ), onyx_touch_rd(onyx_gpi + GPI_GLOB_IRQ),
	    onyx_touch_rd(onyx_gpi + GPI_GPII_IRQ), onyx_touch_rd(onyx_gpi + GPI_ERROR_LOG));
}

static uint32_t onyx_bb_delay_us;

static void
onyx_gpio_configure(unsigned pin, unsigned function, unsigned pull, bool output)
{
	/* Onyx TLMM: [1:0] pull, [5:2] function, [8:6] 6 mA drive, [9] output, [12:11] eGPIO ownership. */
	uint32_t cfg = (pull & 3u) | (function << 2) | (2u << 6) | (output ? 1u << 9 : 0);

	if (onyx_touch_rd(GPIO_CFG(onyx_tlmm, pin)) & ONYX_GPIO_EGPIO_PRESENT) {
		cfg |= ONYX_GPIO_EGPIO_ENABLE;
	}
	onyx_touch_wr(GPIO_CFG(onyx_tlmm, pin), cfg);
}

static inline void
onyx_gpio_set(unsigned pin, bool high)
{
	/* GPIO_IO bit 1 is the output latch; set it before switching to output. */
	onyx_touch_wr(GPIO_IO(onyx_tlmm, pin), high ? 2u : 0u);
}

static void
onyx_gpio_output(unsigned pin, bool high)
{
	onyx_gpio_set(pin, high);
	onyx_gpio_configure(pin, 0, ONYX_PULL_NONE, true);
}

static inline bool
onyx_gpio_get(unsigned pin)
{
	return onyx_touch_rd(GPIO_IO(onyx_tlmm, pin)) & 1;
}

/* Direct GPIO mode-0 SPI transport that avoids QUP/GPI and SMMU completely.
 *
 * Do not repurpose GPIO78 here.  On Onyx the Novatek binding names GPIO78 as
 * its interrupt, but the live display pinctrl also assigns that pad to MDP
 * TE/vsync.  MISO is pulled up so an unpowered or silent slave reads ff
 * instead of floating to 00 (same SM8735 TLMM rule as goodix.c on metroid).
 */
static void
onyx_bitbang_init(void)
{
	int posted = 1;
	PE_parse_boot_argn("onyx_touch_posted", &posted, sizeof(posted));
	if (posted != 0 && onyx_tlmm_fast == 0) {
		onyx_tlmm_fast = ml_io_map_unmappable(ONYX_TLMM_PHYS, ONYX_TLMM_SIZE, VM_WIMG_POSTED);
		if (onyx_tlmm_fast != 0) {
			onyx_posted_active = true;
			printf("onyx-touch: TLMM posted (Device-nGnRE) fast SPI active\n");
		}
	}
	PE_parse_boot_argn("onyx_touch_bb_delay_us", &onyx_bb_delay_us, sizeof(onyx_bb_delay_us));
	if (onyx_bb_delay_us > 10) {
		onyx_bb_delay_us = 10;
	}
	onyx_gpio_output(ONYX_PIN_CS, true);
	onyx_gpio_output(ONYX_PIN_CLK, false);
	onyx_gpio_output(ONYX_PIN_MOSI, false);
	onyx_gpio_configure(ONYX_PIN_MISO, 0, ONYX_PULL_UP, false);
}

static bool
onyx_bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	onyx_gpio_set(ONYX_PIN_CS, false);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
	if (onyx_bb_delay_us) {
		delay_for_interval(onyx_bb_delay_us, NSEC_PER_USEC);
	}
	if (rx && onyx_bb_delay_us == 0 && (!tx || length >= 16)) {
		/* Fast path: register-pinned, 8x-unrolled zero-MOSI RX SPI (~3.5x faster than scalar loop). */
		volatile uint32_t *clk_reg = (volatile uint32_t *)GPIO_IO(onyx_tlmm, ONYX_PIN_CLK);
		volatile uint32_t *miso_reg = (volatile uint32_t *)GPIO_IO(onyx_tlmm, ONYX_PIN_MISO);
		volatile uint32_t *mosi_reg = (volatile uint32_t *)GPIO_IO(onyx_tlmm, ONYX_PIN_MOSI);
		uint32_t start = 0;
		if (tx) {
			uint8_t out = tx[0], in = 0;
			for (int bit = 7; bit >= 0; bit--) {
				*mosi_reg = (out >> bit & 1u) ? 2u : 0u;
				(void)*clk_reg;
				*clk_reg = 2u;
				(void)*clk_reg;
				in = (uint8_t)((in << 1) | (*miso_reg & 1u));
				*clk_reg = 0u;
			}
			rx[0] = in;
			start = 1;
		}
		*mosi_reg = 0u;
		(void)*mosi_reg;
		for (uint32_t i = start; i < length; i++) {
			uint32_t b = 0;
			*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
			rx[i] = (uint8_t)b;
		}
	} else {
		for (uint32_t i = 0; i < length; i++) {
			uint8_t out = tx ? tx[i] : 0, in = 0;

			for (int bit = 7; bit >= 0; bit--) {
				onyx_gpio_set(ONYX_PIN_MOSI, out >> bit & 1);
				/* Flush posted MMIO write and give NT38771 clean setup/hold time. */
				(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CLK));
				if (onyx_bb_delay_us) {
					delay_for_interval(onyx_bb_delay_us, NSEC_PER_USEC);
				}
				onyx_gpio_set(ONYX_PIN_CLK, true);
				(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CLK));
				(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_MISO));
				if (onyx_bb_delay_us) {
					delay_for_interval(onyx_bb_delay_us, NSEC_PER_USEC);
				}
				in = (uint8_t)(in << 1 | onyx_gpio_get(ONYX_PIN_MISO));
				onyx_gpio_set(ONYX_PIN_CLK, false);
				(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CLK));
				if (onyx_bb_delay_us) {
					delay_for_interval(onyx_bb_delay_us, NSEC_PER_USEC);
				}
			}
			if (rx) {
				rx[i] = in;
			}
		}
	}
	onyx_gpio_set(ONYX_PIN_CS, true);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
	if (onyx_bb_delay_us) {
		delay_for_interval(2 * onyx_bb_delay_us, NSEC_PER_USEC);
	}
	return true;
}

static uint32_t
onyx_rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { ONYX_XO_HZ, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

static bool
onyx_clocks_on(void)
{
	uint32_t votes = onyx_touch_rd(ONYX_GCC_VOTE(onyx_gcc));

	onyx_touch_wr(ONYX_GCC_VOTE(onyx_gcc), votes | ONYX_GCC_QUP_VOTES);
	if (onyx_touch_rd(ONYX_GCC_SE4_DFSR(onyx_gcc)) & 1) {
		for (uint32_t level = 0; level < 8; level++) {
			uint32_t hz = onyx_rcg_rate(onyx_touch_rd(ONYX_GCC_SE4_PERF_CFG(onyx_gcc, level)),
			    onyx_touch_rd(ONYX_GCC_SE4_PERF_M(onyx_gcc, level)),
			    onyx_touch_rd(ONYX_GCC_SE4_PERF_N(onyx_gcc, level)));

			if (hz >= 1000000 && (onyx_se_source_hz == 0 || hz < onyx_se_source_hz)) {
				onyx_se_source_hz = hz;
				onyx_se_clock_select = level;
			}
		}
	} else {
		/* Tuna's RCG parent 0 is the 19.2 MHz crystal; HID divider 1 means divide by one. */
		onyx_touch_wr(ONYX_GCC_SE4_CFG(onyx_gcc),
		    (onyx_touch_rd(ONYX_GCC_SE4_CFG(onyx_gcc)) & ~0x371fu) | 1);
		onyx_touch_wr(ONYX_GCC_SE4_CMD(onyx_gcc), onyx_touch_rd(ONYX_GCC_SE4_CMD(onyx_gcc)) | 1);
		for (unsigned i = 0; i < 500 && (onyx_touch_rd(ONYX_GCC_SE4_CMD(onyx_gcc)) & 1); i++) {
			delay_for_interval(10, NSEC_PER_USEC);
		}
		if (onyx_touch_rd(ONYX_GCC_SE4_CMD(onyx_gcc)) & 1) {
			printf("onyx-touch: SE4 clock configuration timed out\n");
			return false;
		}
		onyx_se_source_hz = ONYX_XO_HZ;
		onyx_se_clock_select = 0;
	}
	if (onyx_se_source_hz == 0) {
		printf("onyx-touch: no usable SE4 source clock\n");
		return false;
	}
	onyx_touch_wr(ONYX_GCC_VOTE(onyx_gcc),
	    onyx_touch_rd(ONYX_GCC_VOTE(onyx_gcc)) | ONYX_GCC_QUP_VOTES | ONYX_GCC_SE4_VOTE);
	for (unsigned i = 0; i < 1000; i++) {
		if (!((onyx_touch_rd(ONYX_GCC_M_AHB_CBCR(onyx_gcc)) |
		    onyx_touch_rd(ONYX_GCC_S_AHB_CBCR(onyx_gcc)) |
		    onyx_touch_rd(ONYX_GCC_SE4_CBCR(onyx_gcc))) & ONYX_CLOCK_OFF)) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	printf("onyx-touch: clocks stay off: %#x %#x %#x\n",
	    onyx_touch_rd(ONYX_GCC_M_AHB_CBCR(onyx_gcc)), onyx_touch_rd(ONYX_GCC_S_AHB_CBCR(onyx_gcc)),
	    onyx_touch_rd(ONYX_GCC_SE4_CBCR(onyx_gcc)));
	return false;
}

static const char *
onyx_geni_init(uint32_t hz)
{
	uint32_t divider;

	if ((onyx_touch_rd(GENI_FW_REVISION_RO(onyx_se)) >> 8 & 0xff) != 1) {
		return "SE4 has no SPI firmware";
	}
	if (onyx_touch_rd(GENI_IF_DISABLE_RO(onyx_se)) & 1) {
		/*
		 * Onyx's live FDT and firmware both mark SE4 as GPI-only.  Writing
		 * FIFO state here is not a fallback: it conflicts with the firmware
		 * owner and can reset the AP.  Leave this engine untouched unless a
		 * proper GPI transaction path was explicitly selected.
		 */
		return "SE4 is GPI-only; refusing FIFO access";
	}
	onyx_fifo_depth = onyx_touch_rd(SE_HW_PARAM_0(onyx_se)) >> 16 & 0x3f;
	if (onyx_fifo_depth < 4) {
		return "SE4 reports no FIFO";
	}
	onyx_touch_wr(SE_GSI_EVENT_EN(onyx_se), 0);
	onyx_touch_wr(GENI_M_IRQ_CLEAR(onyx_se), 0xffffffff);
	onyx_touch_wr(GENI_S_IRQ_CLEAR(onyx_se), 0xffffffff);
	onyx_touch_wr(SE_DMA_TX_IRQ_CLR(onyx_se), 0xffffffff);
	onyx_touch_wr(SE_DMA_RX_IRQ_CLR(onyx_se), 0xffffffff);
	onyx_touch_wr(GENI_CGC_CTRL(onyx_se), onyx_touch_rd(GENI_CGC_CTRL(onyx_se)) | 0x7f);
	onyx_touch_wr(SE_DMA_GENERAL_CFG(onyx_se), onyx_touch_rd(SE_DMA_GENERAL_CFG(onyx_se)) | 0xf);
	onyx_touch_wr(GENI_OUTPUT_CTRL(onyx_se), 0x7f);
	onyx_touch_wr(GENI_FORCE_DEFAULT(onyx_se), 1);
	onyx_touch_wr(GENI_DMA_MODE_EN(onyx_se), onyx_touch_rd(GENI_DMA_MODE_EN(onyx_se)) & ~1u);
	onyx_touch_wr(GENI_RX_WATERMARK(onyx_se), onyx_fifo_depth - 3);
	onyx_touch_wr(GENI_RX_RFR_WATERMARK(onyx_se), onyx_fifo_depth - 2);
	onyx_touch_wr(GENI_TX_WATERMARK(onyx_se), 0);
	onyx_touch_wr(SE_IRQ_EN(onyx_se), onyx_touch_rd(SE_IRQ_EN(onyx_se)) | 0xf);
	onyx_touch_wr(GENI_M_IRQ_EN(onyx_se), onyx_touch_rd(GENI_M_IRQ_EN(onyx_se)) | 0x7fc0007f);
	onyx_touch_wr(SPI_LOOPBACK(onyx_se), 0);
	onyx_touch_wr(SPI_DEMUX_SEL(onyx_se), 0);
	onyx_touch_wr(SPI_CPHA(onyx_se), 0);
	onyx_touch_wr(SPI_CPOL(onyx_se), 0);
	onyx_touch_wr(SPI_DEMUX_OUTPUT_INV(onyx_se), 0);
	onyx_touch_wr(SPI_TRANS_CFG(onyx_se), onyx_touch_rd(SPI_TRANS_CFG(onyx_se)) & ~2u);
	onyx_touch_wr(SPI_DELAY_COUNTERS(onyx_se), 0);
	onyx_touch_wr(GENI_TX_PACKING_CFG0(onyx_se), 0x0007f8fe);
	onyx_touch_wr(GENI_TX_PACKING_CFG1(onyx_se), 0x000ffefe);
	onyx_touch_wr(GENI_RX_PACKING_CFG0(onyx_se), 0x0007f8fe);
	onyx_touch_wr(GENI_RX_PACKING_CFG1(onyx_se), 0x000ffefe);
	onyx_touch_wr(GENI_BYTE_GRAN(onyx_se), 0);
	onyx_touch_wr(SPI_WORD_LEN(onyx_se), 4);
	divider = (onyx_se_source_hz + hz - 1) / hz;
	onyx_touch_wr(GENI_CLK_SEL(onyx_se), onyx_se_clock_select & 7);
	onyx_touch_wr(GENI_SER_M_CLK_CFG(onyx_se), (divider ? divider : 1) << 4 | 1);
	return NULL;
}

static void
onyx_geni_drain(uint8_t *rx, uint32_t length, uint32_t *received)
{
	uint32_t status = onyx_touch_rd(GENI_RX_FIFO_STATUS(onyx_se));
	uint32_t words = status & 0x01ffffff, bytes = words * 4;

	if (status & 0x80000000u) {
		uint32_t valid = status >> 28 & 7;
		if (valid && valid < 4) {
			bytes -= 4 - valid;
		}
	}
	for (uint32_t i = 0; i < words; i++) {
		uint32_t word = onyx_touch_rd(GENI_RX_FIFO(onyx_se));
		for (unsigned j = 0; j < 4 && bytes; j++, bytes--) {
			if (*received < length) {
				if (rx) {
					rx[*received] = (uint8_t)(word >> (8 * j));
				}
				(*received)++;
			}
		}
	}
}

static void
onyx_geni_recover(void)
{
	onyx_touch_wr(GENI_M_CMD_CTRL(onyx_se), 1u << 2);
	for (unsigned i = 0; i < 2000 && !(onyx_touch_rd(GENI_M_IRQ_STATUS(onyx_se)) & M_CMD_CANCEL); i++) {
		delay_for_interval(100, NSEC_PER_USEC);
	}
	if (!(onyx_touch_rd(GENI_M_IRQ_STATUS(onyx_se)) & M_CMD_CANCEL)) {
		onyx_touch_wr(GENI_M_CMD_CTRL(onyx_se), 1u << 1);
		for (unsigned i = 0; i < 2000 && !(onyx_touch_rd(GENI_M_IRQ_STATUS(onyx_se)) & M_CMD_ABORT); i++) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	for (unsigned i = 0; i < 64 && (onyx_touch_rd(GENI_RX_FIFO_STATUS(onyx_se)) & 0x01ffffff); i++) {
		(void)onyx_touch_rd(GENI_RX_FIFO(onyx_se));
	}
	onyx_touch_wr(GENI_M_IRQ_CLEAR(onyx_se), 0xffffffff);
}

static bool
onyx_geni_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	static unsigned complaints;
	uint32_t sent = 0, received = 0, status = 0;
	uint64_t deadline;

	for (unsigned i = 0; onyx_touch_rd(GENI_STATUS(onyx_se)) & 1; i++) {
		if (i > 2000) {
			onyx_geni_recover();
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	onyx_touch_wr(GENI_M_IRQ_CLEAR(onyx_se), 0xffffffff);
	onyx_touch_wr(SPI_TX_TRANS_LEN(onyx_se), length);
	onyx_touch_wr(SPI_RX_TRANS_LEN(onyx_se), length);
	onyx_touch_wr(GENI_M_CMD0(onyx_se), SPI_FULL_DUPLEX);
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		while (sent < length && (onyx_touch_rd(GENI_TX_FIFO_STATUS(onyx_se)) & 0x0fffffff) + 1 < onyx_fifo_depth) {
			uint32_t word = 0;
			for (unsigned j = 0; j < 4 && sent < length; j++, sent++) {
				word |= (uint32_t)(tx ? tx[sent] : 0) << (8 * j);
			}
			onyx_touch_wr(GENI_TX_FIFO(onyx_se), word);
		}
		status = onyx_touch_rd(GENI_M_IRQ_STATUS(onyx_se));
		onyx_geni_drain(rx, length, &received);
		if (status & M_ERRORS) {
			break;
		}
		if (status & M_CMD_DONE) {
			onyx_geni_drain(rx, length, &received);
			onyx_touch_wr(GENI_M_IRQ_CLEAR(onyx_se), status);
			if (received == length) {
				return true;
			}
			break;
		}
	}
	if (complaints++ < 8) {
		printf("onyx-touch: SPI transfer %u failed: status %#x sent %u received %u\n",
		    length, status, sent, received);
	}
	onyx_geni_recover();
	return false;
}

static uint32_t onyx_nvt_cached_page = 0xffffffffu;

static inline void
onyx_nvt_invalidate_page_cache(void)
{
	onyx_nvt_cached_page = 0xffffffffu;
}

static bool
onyx_nvt_set_page(uint32_t address)
{
	uint32_t pkey = address >> 7;
	if (pkey == onyx_nvt_cached_page) {
		return true;
	}
	uint8_t page[3] = { 0xff, (uint8_t)(address >> 15), (uint8_t)(address >> 7) };

	if (!onyx_spi_transfer || !onyx_spi_transfer(page, NULL, sizeof(page))) {
		onyx_nvt_cached_page = 0xffffffffu;
		return false;
	}
	onyx_nvt_cached_page = pkey;
	return true;
}

/* Single-transaction streaming THP read for bitbang SPI:
 * Asserts CS once, sends address byte + skips dummy byte, reads 16-byte header,
 * and if seq == last_seq immediately deasserts CS (~40 us). Otherwise streams the
 * remaining payload in the same CS frame with zero memset/memcpy/set_page overhead. */
static bool
onyx_bitbang_thp_read(uint32_t address, uint8_t *out, uint32_t frame_bytes,
    bool seq_init, uint16_t last_seq, bool *same_seq_out)
{
	*same_seq_out = false;
	if (onyx_spi_transfer != onyx_bitbang_transfer || onyx_bb_delay_us != 0 || frame_bytes < 16) {
		return false;
	}
	if (!onyx_nvt_set_page(address)) {
		return false;
	}
	vm_offset_t io_base = (onyx_posted_active && onyx_tlmm_fast != 0) ? onyx_tlmm_fast : onyx_tlmm;
	volatile uint32_t *clk_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_CLK);
	volatile uint32_t *miso_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_MISO);
	volatile uint32_t *mosi_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_MOSI);

	onyx_gpio_set(ONYX_PIN_CS, false);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));

	uint8_t addr_byte = (uint8_t)(address & 0x7f);
	for (int bit = 7; bit >= 0; bit--) {
		*mosi_reg = (addr_byte >> bit & 1u) ? 2u : 0u;
		(void)*clk_reg;
		*clk_reg = 2u;
		(void)*clk_reg;
		(void)*miso_reg;
		*clk_reg = 0u;
	}
	*mosi_reg = 0u;
	(void)*mosi_reg;

	/* Skip 1 dummy byte */
	for (int bit = 0; bit < 8; bit++) {
		*clk_reg = 2u; (void)*miso_reg; *clk_reg = 0u;
	}

	out[0] = addr_byte;
	/* Read 16-byte THP header directly into out[1..16] */
	for (uint32_t i = 1; i <= 16; i++) {
		uint32_t b = 0;
		*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
		out[i] = (uint8_t)b;
	}

	if (seq_init && out[1] == 0xa5 && out[2] == 0x5c) {
		uint16_t hdr_seq = (uint16_t)(out[3] | ((uint16_t)out[4] << 8));
		if (hdr_seq == last_seq) {
			onyx_gpio_set(ONYX_PIN_CS, true);
			(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
			*same_seq_out = true;
			return true;
		}
	}

	/* New frame: stream the remaining bytes in the same CS transaction */
	for (uint32_t i = 17; i <= frame_bytes; i++) {
		uint32_t b = 0;
		*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
		out[i] = (uint8_t)b;
	}

	onyx_gpio_set(ONYX_PIN_CS, true);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
	return true;
}

/* P0-4: Column-windowed THP bitbang read (18x39 column-major, 78B/col).
 * Reads 16B header first; on same_seq returns in ~70 us. On new seq, reads only
 * columns [x0..x1] (~390-546B = ~1.8-2.3 ms instead of 1468B = 6.3 ms) and zeroes
 * outside columns so onyx_thp_process() runs unchanged. */
static bool
onyx_bitbang_thp_window_read(uint32_t address, uint8_t *out, uint32_t frame_bytes,
    bool seq_init, uint16_t last_seq, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1, bool *same_seq_out)
{
	*same_seq_out = false;
	if (onyx_spi_transfer != onyx_bitbang_transfer || onyx_bb_delay_us != 0 || frame_bytes < ONYX_NVT_THP_HDR) {
		return false;
	}
	if (x0 == 0 && x1 >= ONYX_NVT_THP_X - 1 && y0 == 0 && y1 >= ONYX_NVT_THP_Y - 1) {
		return onyx_bitbang_thp_read(address, out, frame_bytes, seq_init, last_seq, same_seq_out);
	}
	if (!onyx_nvt_set_page(address)) {
		return false;
	}
	vm_offset_t io_base = (onyx_posted_active && onyx_tlmm_fast != 0) ? onyx_tlmm_fast : onyx_tlmm;
	volatile uint32_t *clk_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_CLK);
	volatile uint32_t *miso_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_MISO);
	volatile uint32_t *mosi_reg = (volatile uint32_t *)GPIO_IO(io_base, ONYX_PIN_MOSI);

	onyx_gpio_set(ONYX_PIN_CS, false);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));

	uint8_t addr_byte = (uint8_t)(address & 0x7f);
	for (int bit = 7; bit >= 0; bit--) {
		*mosi_reg = (addr_byte >> bit & 1u) ? 2u : 0u;
		(void)*clk_reg;
		*clk_reg = 2u;
		(void)*clk_reg;
		(void)*miso_reg;
		*clk_reg = 0u;
	}
	*mosi_reg = 0u;
	(void)*mosi_reg;
	for (int bit = 0; bit < 8; bit++) {
		*clk_reg = 2u; (void)*miso_reg; *clk_reg = 0u;
	}
	out[0] = addr_byte;
	for (uint32_t i = 1; i <= 16; i++) {
		uint32_t b = 0;
		*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
		out[i] = (uint8_t)b;
	}
	if (seq_init && out[1] == 0xa5 && out[2] == 0x5c) {
		uint16_t hdr_seq = (uint16_t)(out[3] | ((uint16_t)out[4] << 8));
		if (hdr_seq == last_seq) {
			onyx_gpio_set(ONYX_PIN_CS, true);
			(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
			*same_seq_out = true;
			return true;
		}
	}
	const uint32_t col_bytes = ONYX_NVT_THP_Y * 2u;
	const uint32_t y_span = (y1 >= y0 && y1 < ONYX_NVT_THP_Y) ? (y1 - y0 + 1u) : ONYX_NVT_THP_Y;
	/* P0-6: 2D sub-window read when y_span <= 20 (~90-180B total vs 390B column-only = ~0.6-1.0 ms). */
	if (y_span <= 20u) {
		onyx_gpio_set(ONYX_PIN_CS, true);
		(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
		memset(out + 1 + ONYX_NVT_THP_HDR, 0, frame_bytes - ONYX_NVT_THP_HDR);
		uint32_t row_bytes = y_span * 2u;
		for (uint32_t col = x0; col <= x1; col++) {
			uint32_t off = ONYX_NVT_THP_HDR + col * col_bytes + y0 * 2u;
			if (off + row_bytes > frame_bytes) break;
			uint32_t sub_addr = address + off;
			if (!onyx_nvt_set_page(sub_addr)) return false;
			onyx_gpio_set(ONYX_PIN_CS, false);
			(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
			uint8_t sub_byte = (uint8_t)(sub_addr & 0x7f);
			for (int bit = 7; bit >= 0; bit--) {
				*mosi_reg = (sub_byte >> bit & 1u) ? 2u : 0u;
				(void)*clk_reg; *clk_reg = 2u; (void)*clk_reg; (void)*miso_reg; *clk_reg = 0u;
			}
			*mosi_reg = 0u; (void)*mosi_reg;
			for (int bit = 0; bit < 8; bit++) {
				*clk_reg = 2u; (void)*miso_reg; *clk_reg = 0u;
			}
			for (uint32_t i = 0; i < row_bytes; i++) {
				uint32_t b = 0;
				*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
				*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
				out[1 + off + i] = (uint8_t)b;
			}
			onyx_gpio_set(ONYX_PIN_CS, true);
			(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
		}
		return true;
	}
	uint32_t win_off = ONYX_NVT_THP_HDR + x0 * col_bytes;
	uint32_t win_end = ONYX_NVT_THP_HDR + (x1 + 1u) * col_bytes;
	if (win_end > frame_bytes) win_end = frame_bytes;
	if (x0 == 0) {
		for (uint32_t i = 17; i <= win_end; i++) {
			uint32_t b = 0;
			*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
			*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
			out[i] = (uint8_t)b;
		}
		onyx_gpio_set(ONYX_PIN_CS, true);
		(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
		if (win_end < frame_bytes) {
			memset(out + 1 + win_end, 0, frame_bytes - win_end);
		}
		return true;
	}
	onyx_gpio_set(ONYX_PIN_CS, true);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));

	memset(out + 1 + ONYX_NVT_THP_HDR, 0, frame_bytes - ONYX_NVT_THP_HDR);
	uint32_t sub_addr = address + win_off;
	if (!onyx_nvt_set_page(sub_addr)) {
		return false;
	}
	onyx_gpio_set(ONYX_PIN_CS, false);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
	uint8_t sub_byte = (uint8_t)(sub_addr & 0x7f);
	for (int bit = 7; bit >= 0; bit--) {
		*mosi_reg = (sub_byte >> bit & 1u) ? 2u : 0u;
		(void)*clk_reg;
		*clk_reg = 2u;
		(void)*clk_reg;
		(void)*miso_reg;
		*clk_reg = 0u;
	}
	*mosi_reg = 0u;
	(void)*mosi_reg;
	for (int bit = 0; bit < 8; bit++) {
		*clk_reg = 2u; (void)*miso_reg; *clk_reg = 0u;
	}
	for (uint32_t i = win_off; i < win_end; i++) {
		uint32_t b = 0;
		*clk_reg = 2u; b = (*miso_reg & 1u) << 7; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 6; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 5; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 4; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 3; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 2; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u) << 1; *clk_reg = 0u;
		*clk_reg = 2u; b |= (*miso_reg & 1u);      *clk_reg = 0u;
		out[1 + i] = (uint8_t)b;
	}
	onyx_gpio_set(ONYX_PIN_CS, true);
	(void)onyx_touch_rd(GPIO_IO(onyx_tlmm, ONYX_PIN_CS));
	return true;
}

/* Match CTP_SPI_READ: writes (length + 1) bytes and skips command + dummy byte in rx[2..]. */
static bool
onyx_nvt_read(uint32_t address, uint8_t *data, uint32_t length)
{
	if (!onyx_spi_transfer || length < 2 || length >= ONYX_NVT_GPI_MAX) {
		return false;
	}
	onyx_nvt_gpi_tx[0] = (uint8_t)(address & 0x7f);
	memset(onyx_nvt_gpi_tx + 1, 0, length);
	if (!onyx_nvt_set_page(address) ||
	    !onyx_spi_transfer(onyx_nvt_gpi_tx, onyx_nvt_gpi_rx, length + 1)) {
		return false;
	}
	data[0] = onyx_nvt_gpi_tx[0];
	memcpy(data + 1, onyx_nvt_gpi_rx + 2, length - 1);
	return true;
}

static bool
onyx_nvt_write(uint32_t address, const uint8_t *data, uint32_t length)
{
	if (!onyx_spi_transfer || length == 0 || length >= ONYX_NVT_GPI_MAX) {
		return false;
	}
	onyx_nvt_gpi_tx[0] = (uint8_t)(address & 0x7f) | 0x80;
	memcpy(onyx_nvt_gpi_tx + 1, data, length);
	return onyx_nvt_set_page(address) &&
	    onyx_spi_transfer(onyx_nvt_gpi_tx, NULL, length + 1);
}

static bool
onyx_nvt_write_addr(uint32_t address, uint8_t value)
{
	return onyx_nvt_write(address, &value, 1);
}

/* Match nvt_set_extend_custom_cmd(): cmd 0x15 enables report_coordinate. */
static bool
onyx_nvt_set_extend_cmd(uint8_t cmd, uint16_t value)
{
	uint8_t payload[5] = { 0xbf, cmd, (uint8_t)(value & 0xff), (uint8_t)(value >> 8), 0 };
	uint8_t status[2] = { 0 };

	if (!onyx_nvt_write(ONYX_NVT_HOST_CMD, payload, sizeof(payload))) {
		return false;
	}
	for (unsigned i = 0; i < 10; i++) {
		delay_for_interval(10, NSEC_PER_MSEC);
		if (!onyx_nvt_read(ONYX_NVT_HOST_CMD, status, sizeof(status))) {
			return false;
		}
		if (status[1] == 0x00) {
			return true;
		}
	}
	printf("onyx-touch: extend cmd %#x=%#x timed out (status %#x)\n", cmd, value, status[1]);
	return false;
}

struct onyx_nvt_section {
	uint32_t bin_addr;
	uint32_t sram_addr;
	uint32_t size;
	uint32_t crc;
};

static inline uint32_t
onyx_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
onyx_nvt_set_bld_crc_bank(uint32_t saddr_reg, uint32_t sram_addr,
    uint32_t len_reg, uint32_t len, uint32_t crc_reg, uint32_t crc)
{
	uint8_t sbuf[3] = { (uint8_t)sram_addr, (uint8_t)(sram_addr >> 8), (uint8_t)(sram_addr >> 16) };
	uint8_t lbuf[3] = { (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16) };
	uint8_t cbuf[4] = { (uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24) };

	onyx_nvt_write(saddr_reg, sbuf, sizeof(sbuf));
	onyx_nvt_write(len_reg, lbuf, sizeof(lbuf));
	onyx_nvt_write(crc_reg, cbuf, sizeof(cbuf));
}

static bool
onyx_nvt_write_sram_section(const uint8_t *fw, const struct onyx_nvt_section *sec)
{
	uint32_t total = sec->size + 1;
	uint32_t off = 0;

	while (off < total) {
		uint32_t chunk = total - off;
		if (chunk > ONYX_NVT_SRAM_CHUNK) {
			chunk = ONYX_NVT_SRAM_CHUNK;
		}
		if (!onyx_nvt_write(sec->sram_addr + off, fw + sec->bin_addr + off, chunk)) {
			return false;
		}
		off += chunk;
	}
	return true;
}

static bool
onyx_nvt_chip_trim_check(uint8_t trim[8])
{
	static const uint8_t zeros[6] = { 0 };

	printf("onyx-touch: sending NT38771 bootloader reset (0x69 -> 0x3f0fe)\n");
	if (!onyx_nvt_write_addr(ONYX_NVT_SWRST_N8, ONYX_NVT_RST_BOOT)) {
		return false;
	}
	delay_for_interval(10, NSEC_PER_MSEC);
	for (unsigned attempt = 0; attempt < 5; attempt++) {
		onyx_nvt_write(ONYX_NVT_CHIP_TRIM, zeros, sizeof(zeros));
		if (onyx_nvt_read(ONYX_NVT_CHIP_TRIM, trim, 7)) {
			printf("onyx-touch: reset chip-trim[%u](0x3f004) %02x %02x %02x %02x %02x %02x\n",
			    attempt, trim[1], trim[2], trim[3], trim[4], trim[5], trim[6]);
			if ((trim[4] == 'r' || trim[4] == 'q') && trim[5] == 0x87 && trim[6] == 0x03) {
				return true;
			}
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	return false;
}

/* Upload flashless NT38771 firmware image into SRAM (Boot_Update_Firmware). */
static bool
onyx_nvt_upload_firmware(const char *name, const uint8_t *fw, uint64_t size)
{
	struct onyx_nvt_section sec[32];
	uint32_t blocks, bin_data_addr, boundary, info_sec_num, ovly_sec_num, partition;
	uint64_t fw_write_size = 0;
	uint8_t stat[2] = { 0 };

	blocks = (uint32_t)(size >> 12);
	for (uint32_t b = blocks; b > 1; b--) {
		uint64_t end = (uint64_t)b << 12;
		if (memcmp(fw + end - 3, "NVT", 3) == 0 || memcmp(fw + end - 3, "MOD", 3) == 0) {
			fw_write_size = end;
			break;
		}
	}
	if (fw_write_size == 0 || size < 0x40) {
		printf("onyx-touch: fw/%s invalid (no NVT/MOD trailer)\n", name);
		return false;
	}
	if ((uint8_t)(fw[fw_write_size - 0x1000] + fw[fw_write_size - 0xfff]) != 0xff) {
		printf("onyx-touch: fw/%s header checksum mismatch (%02x %02x)\n",
		    name, fw[fw_write_size - 0x1000], fw[fw_write_size - 0xfff]);
		return false;
	}
	bin_data_addr = onyx_le32(fw);
	boundary = bin_data_addr;
	for (uint32_t off = 0x40; off < bin_data_addr; off += 0x10) {
		if (onyx_le32(fw + off - 0xc) != 0 && onyx_le32(fw + off - 8) == 0) {
			boundary = off;
			break;
		}
	}
	info_sec_num = boundary < 0x31 ? 0 : ((boundary - 0x31) >> 4) + 1;
	if ((fw[0x20] >> 1) & 1) {
		info_sec_num++;
	}
	ovly_sec_num = (fw[0x28] & 0x10) ? (fw[0x28] & 0x0f) : 0;
	partition = info_sec_num + 2 + ovly_sec_num;
	if (partition > 32) {
		printf("onyx-touch: fw/%s partition count %u > 32\n", name, partition);
		return false;
	}
	for (uint32_t u = 0; u < partition; u++) {
		if (u == 0) {
			sec[u].bin_addr = onyx_le32(fw + 0x00);
			sec[u].sram_addr = onyx_le32(fw + 0x04);
			sec[u].size = onyx_le32(fw + 0x08);
			sec[u].crc = onyx_le32(fw + 0x18);
		} else if (u == 1) {
			sec[u].bin_addr = onyx_le32(fw + 0x0c);
			sec[u].sram_addr = onyx_le32(fw + 0x10);
			sec[u].size = onyx_le32(fw + 0x14);
			sec[u].crc = onyx_le32(fw + 0x1c);
		} else if (u < info_sec_num + 2) {
			uint32_t off = 0x30 + (u - 2) * 0x10;
			sec[u].sram_addr = onyx_le32(fw + off);
			sec[u].size = onyx_le32(fw + off + 4);
			sec[u].bin_addr = onyx_le32(fw + off + 8);
			sec[u].crc = onyx_le32(fw + off + 12);
		} else {
			uint32_t off = bin_data_addr + (u - 2 - info_sec_num) * 0x10;
			sec[u].sram_addr = onyx_le32(fw + off);
			sec[u].size = onyx_le32(fw + off + 4);
			sec[u].bin_addr = onyx_le32(fw + off + 8);
			sec[u].crc = onyx_le32(fw + off + 12);
		}
		if (sec[u].size != 0 && (uint64_t)sec[u].bin_addr + sec[u].size + 1 > size) {
			printf("onyx-touch: fw/%s section %u out of bounds\n", name, u);
			return false;
		}
	}
	printf("onyx-touch: uploading fw/%s (%llu bytes, %u partitions)\n", name, fw_write_size, partition);
	onyx_nvt_set_bld_crc_bank(ONYX_NVT_BLD_ILM_SADDR, sec[0].sram_addr,
	    ONYX_NVT_BLD_ILM_LEN, sec[0].size, ONYX_NVT_BLD_ILM_CRC, sec[0].crc);
	onyx_nvt_set_bld_crc_bank(ONYX_NVT_BLD_DLM_SADDR, sec[1].sram_addr,
	    ONYX_NVT_BLD_DLM_LEN, sec[1].size, ONYX_NVT_BLD_DLM_CRC, sec[1].crc);
	for (uint32_t u = 0; u < partition; u++) {
		if (sec[u].size == 0) {
			continue;
		}
		if (!onyx_nvt_write_sram_section(fw, &sec[u])) {
			printf("onyx-touch: SRAM write failed at partition %u (sram %#x)\n", u, sec[u].sram_addr);
			return false;
		}
	}
	/* nvt_fw_crc_enable() + nvt_boot_ready() + nvt_check_fw_reset_state(0xa0) */
	onyx_nvt_write_addr(ONYX_NVT_FW_CRC_STAT, 0x00);
	onyx_nvt_write_addr(ONYX_NVT_HOST_CMD, 0xae);
	onyx_nvt_write_addr(ONYX_NVT_BOOT_READY, 0x01);
	delay_for_interval(10, NSEC_PER_MSEC);
	for (unsigned i = 0; i < 20; i++) {
		if (onyx_nvt_read(ONYX_NVT_FW_CRC_STAT, stat, sizeof(stat)) &&
		    stat[1] >= 0xa0 && stat[1] <= 0xaf) {
			printf("onyx-touch: firmware ready (0x31460=%#x)\n", stat[1]);
			return true;
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	printf("onyx-touch: firmware boot timeout (0x31460=%#x)\n", stat[1]);
	return false;
}

static const uint8_t *
onyx_nvt_find_fw_image(const char **name_out, uint64_t *size_out)
{
	static const char *const names[] = {
		"novatek_nt38771_o10u_fw_csot.bin",
		"novatek_nt38771_o10u_fw_tm.bin",
		"novatek_ts_fw.bin",
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		uint64_t size = 0;
		const uint8_t *fw = hakios_image_file("fw", names[i], &size, NULL);
		if (fw != NULL) {
			*name_out = names[i];
			*size_out = size;
			return fw;
		}
	}
	return NULL;
}

/* Probe NT38771; upload SRAM firmware from fw/ if not already running. */
static void
onyx_nvt_probe(bool allow_reset)
{
	uint8_t fw[ONYX_NVT_FW_INFO_BYTES] = { 0 };
	uint8_t ev[8] = { 0 }, host[ONYX_NVT_HOST_POLL_BYTES] = { 0 }, trim[8] = { 0 };
	bool fw_alive = false;
	const char *fw_name = NULL;
	const uint8_t *fw_blob = NULL;
	uint64_t fw_size = 0;
	int coord = 1;

	if (onyx_nvt_read(ONYX_NVT_FW_INFO, fw, sizeof(fw))) {
		fw_alive = ((uint8_t)(fw[1] + fw[2]) == 0xff) && fw[1] != 0 && fw[1] != 0xff;
		printf("onyx-touch: fw-info(0x31478) %02x %02x %02x %02x %02x %02x (%s)\n",
		    fw[1], fw[2], fw[3], fw[4], fw[5], fw[6], fw_alive ? "fw alive" : "no valid fw");
	}
	fw_blob = onyx_nvt_find_fw_image(&fw_name, &fw_size);
	if (fw_blob == NULL) {
		printf("onyx-touch: no NT38771 firmware in fw/\n");
	}
	if (allow_reset || (!fw_alive && fw_blob != NULL)) {
		bool matched = onyx_nvt_chip_trim_check(trim);
		printf("onyx-touch: NT38771 ROM ID %s\n", matched ? "matched (NT38771)" : "did not match");
		if (fw_blob != NULL && onyx_nvt_upload_firmware(fw_name, fw_blob, fw_size)) {
			if (onyx_nvt_read(ONYX_NVT_FW_INFO, fw, sizeof(fw))) {
				fw_alive = ((uint8_t)(fw[1] + fw[2]) == 0xff) && fw[1] != 0 && fw[1] != 0xff;
				printf("onyx-touch: post-upload fw-info(0x31478) %02x %02x %02x %02x %02x %02x (%s)\n",
				    fw[1], fw[2], fw[3], fw[4], fw[5], fw[6], fw_alive ? "fw alive" : "invalid");
			}
		}
	} else if (onyx_nvt_read(ONYX_NVT_CHIP_TRIM, trim, 7)) {
		printf("onyx-touch: passive chip-trim(0x3f004) %02x %02x %02x %02x %02x %02x\n",
		    trim[1], trim[2], trim[3], trim[4], trim[5], trim[6]);
	}
	coord = 0; /* v50 P0-8: opt-in 0x31400 coord mode (touch_coord=1 / onyx_touch_coord=1); pure THP by default */
	PE_parse_boot_argn("touch_coord", &coord, sizeof(coord));
	PE_parse_boot_argn("onyx_touch_coord", &coord, sizeof(coord));
	if (fw_alive && coord != 0) {
		bool ok15 = onyx_nvt_set_extend_cmd(0x15, 1);
		onyx_coord_enabled = ok15;
		printf("onyx-touch: enabling report_coordinate (0x15=1): %s\n", ok15 ? "ok" : "failed");
	}
	if (onyx_nvt_read(ONYX_NVT_EVENT, ev, sizeof(ev))) {
		printf("onyx-touch: event(0x31400) %02x %02x %02x %02x %02x %02x %02x\n",
		    ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
	}
	if (onyx_nvt_read(ONYX_NVT_HOST_POLL, host, sizeof(host))) {
		printf("onyx-touch: host-poll(0x31450) %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    host[1], host[2], host[3], host[4], host[5], host[6], host[7], host[8]);
	}
	{
		uint8_t pinfo[18] = { 0 }, thp[26] = { 0 };
		if (onyx_nvt_read(ONYX_NVT_POLL_INFO, pinfo, sizeof(pinfo))) {
			printf("onyx-touch: poll-info(0x25b40) %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x\n",
			    pinfo[1], pinfo[2], pinfo[3], pinfo[4], pinfo[5], pinfo[6], pinfo[7], pinfo[8],
			    pinfo[9], pinfo[10], pinfo[11], pinfo[12]);
		}
		if (onyx_nvt_read(ONYX_NVT_THP_BUF, thp, sizeof(thp))) {
			printf("onyx-touch: thp(0x31500) %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    thp[1], thp[2], thp[3], thp[4], thp[5], thp[6], thp[7], thp[8],
			    thp[9], thp[10], thp[11], thp[12], thp[13], thp[14], thp[15], thp[16]);
		}
	}
}

static void
onyx_touch_report(const uint8_t *report, uint64_t before, uint64_t looked, uint64_t read_at,
    uint32_t *touches_seen)
{
	/* Validate the whole snapshot before posting any event.  A torn SPI
	 * frame must not clamp bogus coordinates to the edge or release contacts
	 * after half a snapshot has already been delivered to backboardd. */
	uint32_t ids = 0;
	for (unsigned slot = 0; slot < ONYX_NVT_MAX_TOUCHES; slot++) {
		const uint8_t *p = report + 1 + slot * 6;
		unsigned event = p[0] & 7, id = p[0] >> 3;
		if (p[0] == 0 || p[0] == 0xff) {
			continue;
		}
		if (id == 0 || id > ONYX_NVT_MAX_TOUCHES ||
		    (event != 1 && event != 2 && event != 3) ||
		    (ids & (1u << (id - 1)))) {
			return;
		}
		ids |= 1u << (id - 1);
		if (event != 3 && ((((uint32_t)p[1] << 4) | (p[3] >> 4)) >= onyx_max_x ||
		    (((uint32_t)p[2] << 4) | (p[3] & 0xf)) >= onyx_max_y)) {
			return;
		}
	}
	if (ids != 0 && before != 0) {
		hakios_tl("tl: c before %llu seen %llu read %llu\n", before, looked, read_at);
	}
	for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
		onyx_contact[id].seen = false;
	}
	for (unsigned slot = 0; slot < ONYX_NVT_MAX_TOUCHES; slot++) {
		const uint8_t *p = report + 1 + slot * 6;
		unsigned event = p[0] & 7, id = (p[0] >> 3) - 1;
		uint32_t x, y;

		if (id >= ONYX_NVT_MAX_TOUCHES || (event != 1 && event != 2)) {
			continue;
		}
		/* NT36xxx SPI point data: X high, Y high, then both low nibbles. */
		x = ((uint32_t)p[1] << 4) | (p[3] >> 4);
		y = ((uint32_t)p[2] << 4) | (p[3] & 0xf);
		if (onyx_touch_dump && (*touches_seen < 16)) {
			printf("onyx-touch: point slot=%u id=%u ev=%u raw=(%u,%u)\n",
			    slot, id, event, x, y);
		}
		(*touches_seen)++;
		x = x * 65535 / (onyx_max_x - 1);
		y = y * 65535 / (onyx_max_y - 1);
		onyx_contact[id].seen = true;
		if (!onyx_contact[id].down) {
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
		} else if (onyx_contact[id].x != x || onyx_contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		onyx_contact[id].down = true;
		onyx_contact[id].x = x;
		onyx_contact[id].y = y;
	}
	for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
		if (onyx_contact[id].down && !onyx_contact[id].seen) {
			onyx_contact[id].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, id, onyx_contact[id].x, onyx_contact[id].y);
		}
	}
}

static int16_t
onyx_thp_cell(const uint8_t *grid, unsigned x, unsigned y)
{
	unsigned off = 2u * (x * ONYX_NVT_THP_Y + y);

	return (int16_t)((uint16_t)grid[off] | ((uint16_t)grid[off + 1] << 8));
}

/*
 * Decode NT38771 THP raw mutual-cap diff matrix (18x39 column-major int16_t at 0x31540) into
 * multi-touch centroids and post to /dev/hakios-touch. Returns false if not a valid THP frame.
 */
static uint32_t onyx_thp_ok, onyx_thp_same_seq, onyx_thp_crc_bad, onyx_thp_hdr_bad;
static int32_t onyx_thp_max_v;

static bool
onyx_thp_process(const uint8_t *buf, int32_t thresh, uint16_t *last_seq, bool *seq_init,
    uint32_t *touches_seen, uint64_t sample_ts)
{
	uint16_t seq, crc, crc_inv;
	uint32_t magic, sum16 = 0;
	int16_t peak_val[ONYX_NVT_MAX_TOUCHES];
	uint8_t peak_x[ONYX_NVT_MAX_TOUCHES], peak_y[ONYX_NVT_MAX_TOUCHES];
	uint32_t new_x[ONYX_NVT_MAX_TOUCHES], new_y[ONYX_NVT_MAX_TOUCHES];
	unsigned npeaks = 0;
	int32_t min_v = 0, max_v = 0;
	const uint8_t *grid = buf + ONYX_NVT_THP_HDR;
	bool used[ONYX_NVT_MAX_TOUCHES] = { false };
	static unsigned crc_logged;
	static bool crc_trusted;

	if (buf[0] != 0xa5 || buf[1] != 0x5c) {
		onyx_thp_hdr_bad++;
		return false;
	}
	magic = onyx_le32(buf + 8);
	crc = (uint16_t)(buf[4] | ((uint16_t)buf[5] << 8));
	crc_inv = (uint16_t)(buf[12] | ((uint16_t)buf[13] << 8));
	if ((magic != 0x01fb && magic != 0x0509) || ((crc ^ 0xffffU) != crc_inv)) {
		onyx_thp_hdr_bad++;
		return false;
	}
	seq = (uint16_t)(buf[2] | ((uint16_t)buf[3] << 8));
	if (*seq_init && seq == *last_seq) {
		onyx_thp_same_seq++;
		return true;
	}
	/* Header magic (0xa5 0x5c, 0x01fb/0x0509) and crc/crc_inv complement already validate the frame.
	 * Do NOT latch on -(sum16) == crc: NT38771 THP frames use a different checksum over the header/payload,
	 * so a single accidental match permanently latched crc_trusted=true and dropped all subsequent touches. */
	(void)sum16;
	(void)crc_logged;
	(void)crc_trusted;
	onyx_thp_ok++;
	*last_seq = seq;
	*seq_init = true;

	int32_t hold_thresh = (thresh * 60) / 100;
	if (hold_thresh < 40) hold_thresh = 40;

	/* Scan 18x39 mutual-cap diff grid for local 3x3 maxima above hold_thresh. */
	int16_t cand_val[32];
	uint8_t cand_x[32], cand_y[32];
	unsigned ncands = 0;

	for (unsigned y = 0; y < ONYX_NVT_THP_Y; y++) {
		for (unsigned x = 0; x < ONYX_NVT_THP_X; x++) {
			int16_t v = onyx_thp_cell(grid, x, y);
			if (v < min_v) min_v = v;
			if (v > max_v) max_v = v;
			if (v > onyx_thp_max_v) onyx_thp_max_v = v;
			/* Reject corrupted SPI spikes (>12000) and values below hold threshold. */
			if (v < hold_thresh || v > 12000) {
				continue;
			}
			bool is_peak = true;
			int32_t nb_sum = 0;
			int16_t nb_max = 0;
			for (int dy = -1; dy <= 1 && is_peak; dy++) {
				for (int dx = -1; dx <= 1; dx++) {
					int nx = (int)x + dx, ny = (int)y + dy;
					if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 ||
					    nx >= (int)ONYX_NVT_THP_X || ny >= (int)ONYX_NVT_THP_Y) {
						continue;
					}
					int16_t nb = onyx_thp_cell(grid, (unsigned)nx, (unsigned)ny);
					if (nb > 12000) {
						continue;
					}
					if (nb > v || (nb == v && (ny < (int)y || (ny == (int)y && nx < (int)x)))) {
						is_peak = false;
						break;
					}
					if (nb > 0) {
						nb_sum += nb;
						if (nb > nb_max) nb_max = nb;
					}
				}
			}
			/* A real capacitive finger touch spreads into neighboring cells; single-cell spikes are noise. */
			if (!is_peak || (nb_max < 25 && nb_sum < 45)) {
				continue;
			}
			if (ncands < 32) {
				cand_x[ncands] = (uint8_t)x;
				cand_y[ncands] = (uint8_t)y;
				cand_val[ncands] = v;
				ncands++;
			}
		}
	}
	/* Sort candidates strongest-first and apply 5x5 non-maximum suppression so a wide thumb never splits into two ghost touches. */
	for (unsigned i = 0; i < ncands; i++) {
		for (unsigned j = i + 1; j < ncands; j++) {
			if (cand_val[j] > cand_val[i]) {
				int16_t tv = cand_val[i]; cand_val[i] = cand_val[j]; cand_val[j] = tv;
				uint8_t tx = cand_x[i]; cand_x[i] = cand_x[j]; cand_x[j] = tx;
				uint8_t ty = cand_y[i]; cand_y[i] = cand_y[j]; cand_y[j] = ty;
			}
		}
	}
	for (unsigned i = 0; i < ncands && npeaks < ONYX_NVT_MAX_TOUCHES; i++) {
		bool suppressed = false;
		for (unsigned j = 0; j < npeaks; j++) {
			int dx = (int)cand_x[i] - (int)peak_x[j];
			int dy = (int)cand_y[i] - (int)peak_y[j];
			if (dx >= -2 && dx <= 2 && dy >= -2 && dy <= 2) {
				suppressed = true;
				break;
			}
		}
		if (!suppressed) {
			peak_x[npeaks] = cand_x[i];
			peak_y[npeaks] = cand_y[i];
			peak_val[npeaks] = cand_val[i];
			npeaks++;
		}
	}
	if (onyx_touch_dump && (*touches_seen < 6) && npeaks > 0) {
		printf("onyx-touch: thp seq=%#x min=%d max=%d peaks=%u\n",
		    seq, min_v, max_v, npeaks);
	}

	for (unsigned i = 0; i < npeaks; i++) {
		int64_t wsum = 0, wx = 0, wy = 0;
		for (int dy = -1; dy <= 1; dy++) {
			for (int dx = -1; dx <= 1; dx++) {
				int nx = (int)peak_x[i] + dx, ny = (int)peak_y[i] + dy;
				if (nx < 0 || ny < 0 || nx >= (int)ONYX_NVT_THP_X || ny >= (int)ONYX_NVT_THP_Y) {
					continue;
				}
				int16_t w = onyx_thp_cell(grid, (unsigned)nx, (unsigned)ny);
				if (w > 20 && w <= 12000) {
					wsum += w;
					wx += (int64_t)w * nx;
					wy += (int64_t)w * ny;
				}
			}
		}
		if (wsum <= 0) {
			wsum = 1;
			wx = peak_x[i];
			wy = peak_y[i];
		}
		/* Map [0.25 .. N - 1.25] -> [0..65535] symmetrically (center exact, full edge reach for Back/Home/CC gestures). */
		int64_t sx = ((4 * wx - wsum) * 65535) / ((4 * (int64_t)ONYX_NVT_THP_X - 6) * wsum);
		int64_t sy = ((4 * wy - wsum) * 65535) / ((4 * (int64_t)ONYX_NVT_THP_Y - 6) * wsum);
		new_x[i] = sx < 0 ? 0 : (sx > 65535 ? 65535U : (uint32_t)sx);
		new_y[i] = sy < 0 ? 0 : (sy > 65535 ? 65535U : (uint32_t)sy);
	}

	for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
		onyx_contact[id].seen = false;
	}
	/* Match active contacts to nearest detected peaks for stable slot IDs (hysteresis: hold_thresh keeps them alive). */
	for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
		if (!onyx_contact[id].down) {
			continue;
		}
		int best = -1;
		uint64_t best_d2 = 12000ULL * 12000ULL;
		for (unsigned i = 0; i < npeaks; i++) {
			if (used[i]) {
				continue;
			}
			int64_t dx = (int64_t)new_x[i] - (int64_t)onyx_contact[id].x;
			int64_t dy = (int64_t)new_y[i] - (int64_t)onyx_contact[id].y;
			uint64_t d2 = (uint64_t)(dx * dx + dy * dy);
			if (d2 < best_d2) {
				best_d2 = d2;
				best = (int)i;
			}
		}
		if (best >= 0) {
			unsigned bi = (unsigned)best;
			used[bi] = true;
			onyx_contact[id].seen = true;
			onyx_contact[id].miss = 0;
			/* Velocity-adaptive EMA filter: suppresses stationary mutual-cap jitter without step deadzone or swipe lag. */
			int64_t rdx = (int64_t)new_x[bi] - (int64_t)onyx_contact[id].fx;
			int64_t rdy = (int64_t)new_y[bi] - (int64_t)onyx_contact[id].fy;
			int64_t dist = (rdx < 0 ? -rdx : rdx) + (rdy < 0 ? -rdy : rdy);
			int64_t alpha_num = dist < 18 ? 1 : (dist < 80 ? 3 : (dist < 220 ? 5 : 8));
			uint32_t fx = (uint32_t)((int64_t)onyx_contact[id].fx + (rdx * alpha_num) / 8);
			uint32_t fy = (uint32_t)((int64_t)onyx_contact[id].fy + (rdy * alpha_num) / 8);
			onyx_contact[id].fx = fx;
			onyx_contact[id].fy = fy;
			int64_t mdx = (int64_t)fx - (int64_t)onyx_contact[id].x;
			int64_t mdy = (int64_t)fy - (int64_t)onyx_contact[id].y;
			if (mdx < 0) mdx = -mdx;
			if (mdy < 0) mdy = -mdy;
			if (mdx + mdy >= 12) {
				if (onyx_touch_dump && (*touches_seen < 24) && ((*touches_seen % 4) == 0)) {
					printf("onyx-touch: thp MOVE id=%u cell=(%u,%u) val=%d norm=(%u,%u)\n",
					    id, peak_x[bi], peak_y[bi], peak_val[bi], fx, fy);
				}
				hakios_touch_post_at(HAKIOS_TOUCH_MOVE, id, fx, fy, sample_ts);
				onyx_contact[id].x = fx;
				onyx_contact[id].y = fy;
			}
			(*touches_seen)++;
		}
	}
	/* New contacts require the full down threshold (thresh) to avoid hover/noise ghost taps. */
	for (unsigned i = 0; i < npeaks; i++) {
		if (used[i] || peak_val[i] < thresh) {
			continue;
		}
		for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
			if (!onyx_contact[id].down && !onyx_contact[id].seen) {
				onyx_contact[id].down = true;
				onyx_contact[id].seen = true;
				onyx_contact[id].miss = 0;
				onyx_contact[id].x = new_x[i];
				onyx_contact[id].y = new_y[i];
				onyx_contact[id].fx = new_x[i];
				onyx_contact[id].fy = new_y[i];
				if (onyx_touch_dump && (*touches_seen < 24)) {
					printf("onyx-touch: thp DOWN id=%u cell=(%u,%u) val=%d norm=(%u,%u)\n",
					    id, peak_x[i], peak_y[i], peak_val[i], new_x[i], new_y[i]);
				}
				(*touches_seen)++;
				hakios_touch_post_at(HAKIOS_TOUCH_DOWN, id, new_x[i], new_y[i], sample_ts);
				break;
			}
		}
	}
	for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
		if (onyx_contact[id].down && !onyx_contact[id].seen) {
			/* 1-frame lift grace when grid still shows faint touch energy prevents edge-swipe soft cancels. */
			if (onyx_contact[id].miss == 0 && max_v >= hold_thresh / 2) {
				onyx_contact[id].miss = 1;
				continue;
			}
			onyx_contact[id].down = false;
			onyx_contact[id].miss = 0;
			if (onyx_touch_dump && (*touches_seen < 24)) {
				printf("onyx-touch: thp UP   id=%u norm=(%u,%u)\n",
				    id, onyx_contact[id].x, onyx_contact[id].y);
			}
			hakios_touch_post(HAKIOS_TOUCH_UP, id, onyx_contact[id].x, onyx_contact[id].y);
		}
	}
	return true;
}

static uint64_t
onyx_micros_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static void
onyx_touch_poll_loop(uint32_t default_poll_us)
{
	static uint8_t thp_pkt[ONYX_NVT_THP_FRAME_BYTES + 2];
	uint32_t poll_us = default_poll_us, touches = 0, reads = 0, polls = 0;
	int32_t thresh = 130;
	uint64_t before = 0;
	uint8_t report[ONYX_NVT_REPORT];
	uint16_t last_seq = 0;
	bool seq_init = false, thp_announced = false;
	unsigned non_empty = 0;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	if (poll_us < 1000 || poll_us > 100000) {
		poll_us = default_poll_us;
	}
	PE_parse_boot_argn("touch_thp_thresh", &thresh, sizeof(thresh));
	if (thresh < 20 || thresh > 5000) {
		thresh = 130;
	}
	PE_parse_boot_argn("touch_max_x", &onyx_max_x, sizeof(onyx_max_x));
	PE_parse_boot_argn("touch_max_y", &onyx_max_y, sizeof(onyx_max_y));
	if (onyx_max_x < 2) onyx_max_x = 1280;
	if (onyx_max_y < 2) onyx_max_y = 2772;
	PE_parse_boot_argn("touch_dump", &onyx_touch_dump, sizeof(onyx_touch_dump));
	int touch_cpu = (real_ncpus >= 4) ? 3 : -1;
	PE_parse_boot_argn("touch_cpu", &touch_cpu, sizeof(touch_cpu));
	if (touch_cpu >= 0 && (unsigned)touch_cpu < real_ncpus && processor_array[touch_cpu] != NULL) {
		thread_bind(processor_array[touch_cpu]);
		printf("onyx-touch: bound poll thread to CPU %d\n", touch_cpu);
	}
	printf("onyx-touch: polling THP(0x31500) + 0x31400 every %u us (thresh=%d, posted=%u, TE/GPIO78 preserved)\n",
	    poll_us, thresh, onyx_posted_active ? 1u : 0u);
	uint8_t thp_hdr[18];
	uint64_t active_until = 0;
	uint64_t last_new_seq_us = 0;
	uint32_t frame_period_us = 8333;
	uint32_t same_streak = 0;
	uint64_t spi_full_us_sum = 0;
	uint32_t spi_full_cnt = 0;
	uint32_t spi_win_cnt = 0;
	uint32_t win_streak = 0;
	uint32_t touch_window = 1;
	PE_parse_boot_argn("onyx_touch_window", &touch_window, sizeof(touch_window));
	uint32_t coord_silent_while_thp = 0;
	onyx_nvt_invalidate_page_cache();
	for (;;) {
		uint64_t sample_ts = mach_absolute_time();
		uint64_t looked = onyx_micros_now();
		/* GPIO78 is shared with MDP TE/vsync: read-only hint, never rely on edge alone. */
		bool asserted = !onyx_gpio_get(ONYX_PIN_IRQ);
		bool skip_full = false;
		bool used_stream = false;

		polls++;
		/* P0-6 fast path: 61-byte 0x31400 coordinate event mode (~0.28 ms over bitbang SPI = 240-500+ Hz). */
		if (onyx_coord_enabled) {
			if (onyx_nvt_read(ONYX_NVT_EVENT, report, sizeof(report))) {
				uint64_t read_at = onyx_micros_now();
				bool has_evt = (report[1] != 0 && report[1] != 0xff);
				if (has_evt) {
					uint32_t prev_t = touches;
					onyx_touch_report(report, before, looked, read_at, &touches);
					if (touches != prev_t) {
						if (!onyx_coord_live) {
							onyx_coord_live = true;
							printf("onyx-touch: 0x31400 fast coord mode ACTIVE (~%llu us/read, THP bypassed)\n",
							    read_at - looked);
						}
						spi_full_us_sum += (read_at - looked);
						spi_full_cnt++;
						reads++;
						skip_full = true;
					}
				} else if (onyx_coord_live) {
					/* Live coord mode: empty snapshot means no fingers down (release any active contacts). */
					onyx_touch_report(report, before, looked, read_at, &touches);
					spi_full_us_sum += (read_at - looked);
					spi_full_cnt++;
					reads++;
					skip_full = true;
				}
			}
		}
		/* Streaming THP path (v39 P0-1: zero blind-zone 2D window — win_tail=0, velocity prediction, instant full-screen fallback). */
		static uint32_t prev_col[ONYX_NVT_MAX_TOUCHES], prev_row[ONYX_NVT_MAX_TOUCHES];
		static bool prev_valid[ONYX_NVT_MAX_TOUCHES];
		if (!skip_full && onyx_spi_transfer == onyx_bitbang_transfer && onyx_bb_delay_us == 0) {
			bool same_seq = false;
			uint32_t wx0 = 0, wx1 = ONYX_NVT_THP_X - 1u;
			uint32_t wy0 = 0, wy1 = ONYX_NVT_THP_Y - 1u;
			bool use_win = false;
			if (touch_window && seq_init && win_streak < 12u) {
				uint32_t cmin = ONYX_NVT_THP_X, cmax = 0;
				uint32_t rmin = ONYX_NVT_THP_Y, rmax = 0;
				unsigned nact = 0;
				for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
					if (onyx_contact[id].down) {
						uint32_t col = (onyx_contact[id].x * (ONYX_NVT_THP_X - 1u) + 32767u) / 65535u;
						uint32_t row = (onyx_contact[id].y * (ONYX_NVT_THP_Y - 1u) + 32767u) / 65535u;
						if (col < cmin) cmin = col;
						if (col > cmax) cmax = col;
						if (row < rmin) rmin = row;
						if (row > rmax) rmax = row;
						if (prev_valid[id]) {
							int32_t dx = (int32_t)col - (int32_t)prev_col[id];
							int32_t dy = (int32_t)row - (int32_t)prev_row[id];
							if (dx < -4) dx = -4; else if (dx > 4) dx = 4;
							if (dy < -8) dy = -8; else if (dy > 8) dy = 8;
							int32_t pc = (int32_t)col + dx;
							int32_t pr = (int32_t)row + dy;
							if (pc < 0) pc = 0; else if (pc >= (int32_t)ONYX_NVT_THP_X) pc = (int32_t)ONYX_NVT_THP_X - 1;
							if (pr < 0) pr = 0; else if (pr >= (int32_t)ONYX_NVT_THP_Y) pr = (int32_t)ONYX_NVT_THP_Y - 1;
							if ((uint32_t)pc < cmin) cmin = (uint32_t)pc;
							if ((uint32_t)pc > cmax) cmax = (uint32_t)pc;
							if ((uint32_t)pr < rmin) rmin = (uint32_t)pr;
							if ((uint32_t)pr > rmax) rmax = (uint32_t)pr;
						}
						nact++;
					}
				}
				if (nact > 0) {
					uint32_t pad = 3u;
					uint32_t ypad = 6u;
					uint32_t lo = cmin >= pad ? cmin - pad : 0u;
					uint32_t hi = (cmax + pad < ONYX_NVT_THP_X) ? (cmax + pad) : (ONYX_NVT_THP_X - 1u);
					uint32_t ylo = rmin >= ypad ? rmin - ypad : 0u;
					uint32_t yhi = (rmax + ypad < ONYX_NVT_THP_Y) ? (rmax + ypad) : (ONYX_NVT_THP_Y - 1u);
					if (hi - lo + 1u <= 13u) {
						wx0 = lo; wx1 = hi;
						wy0 = ylo; wy1 = yhi;
						use_win = true;
					}
				}
			}
			if (onyx_bitbang_thp_window_read(ONYX_NVT_THP_BUF, thp_pkt, ONYX_NVT_THP_FRAME_BYTES,
			    seq_init, last_seq, wx0, wx1, wy0, wy1, &same_seq)) {
				used_stream = true;
				if (same_seq) {
					onyx_thp_same_seq++;
					same_streak++;
					reads++;
					skip_full = true;
				} else {
					if (use_win && thp_pkt[1] == 0xa5 && thp_pkt[2] == 0x5c) {
						const uint8_t *grid = thp_pkt + 1 + ONYX_NVT_THP_HDR;
						int32_t hold_thresh = (thresh * 60) / 100;
						if (hold_thresh < 40) hold_thresh = 40;
						int32_t win_max_v = 0;
						uint32_t win_max_c = wx0, win_max_r = wy0;
						for (uint32_t c = wx0; c <= wx1; c++) {
							const uint8_t *colp = grid + c * (ONYX_NVT_THP_Y * 2u);
							for (uint32_t r = wy0; r <= wy1; r++) {
								int16_t v = (int16_t)((uint16_t)colp[r * 2u] | ((uint16_t)colp[r * 2u + 1u] << 8));
								if (v > win_max_v) {
									win_max_v = v;
									win_max_c = c;
									win_max_r = r;
								}
							}
						}
						bool at_edge = (wx0 > 0u && win_max_c == wx0) ||
						    (wx1 + 1u < ONYX_NVT_THP_X && win_max_c == wx1) ||
						    (wy0 > 0u && win_max_r == wy0) ||
						    (wy1 + 1u < ONYX_NVT_THP_Y && win_max_r == wy1);
						if (win_max_v < hold_thresh || at_edge) {
							bool fb_same = false;
							if (onyx_bitbang_thp_read(ONYX_NVT_THP_BUF, thp_pkt, ONYX_NVT_THP_FRAME_BYTES,
							    false, last_seq, &fb_same)) {
								use_win = false;
							}
						}
					}
					spi_full_us_sum += onyx_micros_now() - looked;
					spi_full_cnt++;
					if (use_win) {
						spi_win_cnt++;
						win_streak++;
					} else {
						win_streak = 0;
					}
				}
			}
		} else if (!skip_full && seq_init && onyx_nvt_read(ONYX_NVT_THP_BUF, thp_hdr, 17)) {
			const uint8_t *h = thp_hdr + 1;
			if (h[0] == 0xa5 && h[1] == 0x5c) {
				uint16_t hdr_seq = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
				if (hdr_seq == last_seq) {
					onyx_thp_same_seq++;
					reads++;
					skip_full = true;
				}
			}
		}
		if (onyx_posted_active && onyx_thp_hdr_bad >= 16 && onyx_thp_ok < 4) {
			printf("onyx-touch: posted SPI hdr_bad=%u, falling back to Device-nGnRnE\n", onyx_thp_hdr_bad);
			onyx_posted_active = false;
		}
		if (onyx_spi_transfer == onyx_gpi_transfer && onyx_gpi_state.transfer_failed) {
			printf("onyx-touch: GPI SPI failed during polling; switching live to bitbang SPI\n");
			onyx_bitbang_init();
			onyx_spi_transfer = onyx_bitbang_transfer;
			onyx_nvt_invalidate_page_cache();
		}
		if (!skip_full) {
			bool got_thp = used_stream || onyx_nvt_read(ONYX_NVT_THP_BUF, thp_pkt, ONYX_NVT_THP_FRAME_BYTES + 1);
			if (got_thp && !used_stream) {
				spi_full_us_sum += onyx_micros_now() - looked;
				spi_full_cnt++;
			}
			if (got_thp &&
			    onyx_thp_process(thp_pkt + 1, thresh, &last_seq, &seq_init, &touches, sample_ts)) {
				if (last_new_seq_us != 0 && looked > last_new_seq_us) {
					uint64_t dt = looked - last_new_seq_us;
					if (dt >= 3500 && dt <= 18000) {
						frame_period_us = (uint32_t)((frame_period_us * 3u + (uint32_t)dt) / 4u);
					}
				}
				for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
					if (onyx_contact[id].down) {
						prev_col[id] = (onyx_contact[id].x * (ONYX_NVT_THP_X - 1u) + 32767u) / 65535u;
						prev_row[id] = (onyx_contact[id].y * (ONYX_NVT_THP_Y - 1u) + 32767u) / 65535u;
						prev_valid[id] = true;
					} else {
						prev_valid[id] = false;
					}
				}
				last_new_seq_us = looked;
				same_streak = 0;
				reads++;
				if (!thp_announced) {
					thp_announced = true;
					printf("onyx-touch: live THP 18x39 tracking active (seq=%#x, %s)\n",
					    last_seq, onyx_spi_transfer == onyx_gpi_transfer ? "gpi-spi=19.2MHz" : "stream-spi=1");
				}
				if (onyx_coord_enabled && !onyx_coord_live) {
					bool thp_down = false;
					for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
						if (onyx_contact[id].down) { thp_down = true; break; }
					}
					if (thp_down && ++coord_silent_while_thp >= 4) {
						onyx_coord_enabled = false;
						printf("onyx-touch: 0x31400 silent during touch; auto-fallback to THP 0x31500\n");
					}
				}
			} else if (onyx_nvt_read(ONYX_NVT_EVENT, report, sizeof(report))) {
				uint64_t read_at = onyx_micros_now();
				if (reads++ == 0 ||
				    (onyx_touch_dump && report[1] != 0 && report[1] != 0xff && non_empty++ < 8)) {
					printf("onyx-touch: poll[%u] irq=%u data %02x %02x %02x %02x %02x %02x %02x %02x\n",
					    reads - 1, asserted, report[1], report[2], report[3], report[4],
					    report[5], report[6], report[7], report[8]);
				}
				onyx_touch_report(report, before, looked, read_at, &touches);
			}
		}
		before = looked;
		static uint64_t last_stat_us = 0;
		uint64_t stat_now_us = onyx_micros_now();
		if (last_stat_us == 0) {
			last_stat_us = stat_now_us;
		} else if (stat_now_us - last_stat_us >= 30000000ULL) {
			last_stat_us = stat_now_us;
			uint32_t spi_avg = spi_full_cnt ? (uint32_t)(spi_full_us_sum / spi_full_cnt) : 0;
			printf("onyx-touch: %u reads in %u polls, %u pts, irq=%u (ok=%u same=%u win=%u crc_bad=%u hdr_bad=%u max_v=%d spi=%uus seq=%#x)\n",
			    reads, polls, touches, onyx_gpio_get(ONYX_PIN_IRQ),
			    onyx_thp_ok, onyx_thp_same_seq, spi_win_cnt, onyx_thp_crc_bad, onyx_thp_hdr_bad, onyx_thp_max_v, spi_avg, last_seq);
			onyx_thp_max_v = 0;
			spi_full_us_sum = 0;
			spi_full_cnt = 0;
			spi_win_cnt = 0;
		}
		{
			/* Adaptive 240Hz+ polling: 1000 us target while touching + 250 ms tail, 400 us backoff on same-seq. */
			bool any_down = false;
			for (unsigned id = 0; id < ONYX_NVT_MAX_TOUCHES; id++) {
				if (onyx_contact[id].down) {
					any_down = true;
					break;
				}
			}
			uint64_t now_us = onyx_micros_now();
			if (any_down) {
				active_until = now_us + 250000ULL;
			}
			bool hot = any_down || (now_us < active_until);
			uint32_t sleep_us;
			if (hot) {
				/* P0-10: cap active sleep strictly <= 1500 us (<= 2500 us in tail) so moves never drift >13 ms on 120 Hz. */
				uint32_t max_hot_sleep = any_down ? 1500u : 2500u;
				if (!skip_full && last_new_seq_us != 0 && frame_period_us >= 3500) {
					uint32_t cap_period = frame_period_us > 5500u ? 5500u : frame_period_us;
					uint64_t next_due = last_new_seq_us + cap_period + 150u;
					sleep_us = (next_due > now_us) ? (uint32_t)(next_due - now_us) : 150u;
					if (sleep_us > max_hot_sleep) sleep_us = max_hot_sleep;
				} else if (skip_full) {
					sleep_us = (same_streak >= 2u) ? 800u : 450u;
				} else {
					uint64_t elapsed = now_us - looked;
					sleep_us = elapsed < 800u ? (uint32_t)(800u - elapsed) : 150u;
				}
			} else {
				/* Idle (no finger > 250 ms): phase-locked 1-2x frame_period (~12-16 ms) cuts same_seq & idle CPU burn. */
				if (!skip_full && last_new_seq_us != 0 && frame_period_us >= 3500) {
					uint32_t mult = (frame_period_us < 10000u) ? 2u : 1u;
					uint64_t next_due = last_new_seq_us + (uint64_t)frame_period_us * mult + 250u;
					sleep_us = (next_due > now_us) ? (uint32_t)(next_due - now_us) : 500u;
					if (sleep_us > 16500u) sleep_us = 16500u;
				} else {
					uint32_t idle_target = poll_us > 8000u ? poll_us : 8000u;
					uint64_t elapsed = now_us - looked;
					sleep_us = elapsed < idle_target ? (uint32_t)(idle_target - elapsed) : 500u;
				}
			}

			delay_for_interval(sleep_us, NSEC_PER_USEC);
		}
	}
}

static void
onyx_touch_run(void)
{
	const char *problem;

	onyx_tlmm = ml_io_map(ONYX_TLMM_PHYS, ONYX_TLMM_SIZE);
	onyx_gcc = ml_io_map(ONYX_GCC_PHYS, ONYX_GCC_SIZE);
	if (!onyx_tlmm || !onyx_gcc) {
		printf("onyx-touch: cannot map TLMM/GCC\n");
		return;
	}
	if (!onyx_clocks_on()) {
		return;
	}
	onyx_se = ml_io_map(ONYX_SE4_PHYS, ONYX_SE_SIZE);
	if (!onyx_se) {
		printf("onyx-touch: cannot map QUPv3 SE4\n");
		return;
	}
	printf("onyx-touch: SE4 firmware %#x interface %#x parameters %#x source %u Hz select %u\n",
	    onyx_touch_rd(GENI_FW_REVISION_RO(onyx_se)), onyx_touch_rd(GENI_IF_DISABLE_RO(onyx_se)),
	    onyx_touch_rd(SE_HW_PARAM_0(onyx_se)), onyx_se_source_hz, onyx_se_clock_select);
	problem = onyx_geni_init(1000000);
	if (problem != NULL) {
		printf("onyx-touch: %s\n", problem);
		return;
	}
	/* Tuna pinctrl assigns QUP1 SE4 to function 1 on GPIO16..19; leave GPIO78 TE untouched. */
	onyx_gpio_configure(ONYX_PIN_MISO, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
	onyx_gpio_configure(ONYX_PIN_MOSI, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
	onyx_gpio_configure(ONYX_PIN_CLK, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
	onyx_gpio_configure(ONYX_PIN_CS, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
	onyx_spi_transfer = onyx_geni_transfer;
	onyx_nvt_probe(false);
	onyx_touch_poll_loop(4000);
}

/* Direct GPIO SPI transport: avoids GPI-only SE4 and SMMU while preserving display TE/vsync. */
static void
onyx_touch_bitbang_run(void)
{
	int reset = 1;

	onyx_tlmm = ml_io_map(ONYX_TLMM_PHYS, ONYX_TLMM_SIZE);
	if (!onyx_tlmm) {
		printf("onyx-touch: cannot map TLMM for direct SPI\n");
		return;
	}
	onyx_bitbang_init();
	onyx_spi_transfer = onyx_bitbang_transfer;
	PE_parse_boot_argn("onyx_touch_reset", &reset, sizeof(reset));
	onyx_nvt_probe(reset == 1);
	onyx_touch_poll_loop(4000);
}

/* Staged GPI/SMMU transport for QUP1 SE4. */
static bool
onyx_touch_gpi_run(void)
{
	int live = 1, stage = 5, skip_pins = 0, reset = 1;

	PE_parse_boot_argn("onyx_touch_gpi_stage", &stage, sizeof(stage));
	PE_parse_boot_argn("onyx_touch_gpi_skip_pins", &skip_pins, sizeof(skip_pins));
	if (PE_parse_boot_argn("onyx_touch_gpi_live", &live, sizeof(live))) {
		stage = live == 1 ? 5 : stage;
	}
	/* SE4 clocks are off at handoff (GCC_SE4_CBCR bit 31 = 1); vote clocks before reading SE4. */
	onyx_tlmm = ml_io_map(ONYX_TLMM_PHYS, ONYX_TLMM_SIZE);
	onyx_gcc = ml_io_map(ONYX_GCC_PHYS, ONYX_GCC_SIZE);
	if (!onyx_tlmm || !onyx_gcc || !onyx_clocks_on()) {
		printf("onyx-touch: cannot prepare TLMM/GCC for GPI\n");
		return false;
	}
	printf("onyx-touch: GPI checkpoint 1: clocks are live\n");
	onyx_se = ml_io_map(ONYX_SE4_PHYS, ONYX_SE_SIZE);
	if (!onyx_se || !(onyx_touch_rd(GENI_IF_DISABLE_RO(onyx_se)) & 1)) {
		printf("onyx-touch: SE4 is not in the expected GPI-only mode\n");
		return false;
	}
	printf("onyx-touch: GPI checkpoint 2: SE4 fw %#x iface %#x hw %#x (read-only)\n",
	    onyx_touch_rd(GENI_FW_REVISION_RO(onyx_se)),
	    onyx_touch_rd(GENI_IF_DISABLE_RO(onyx_se)),
	    onyx_touch_rd(SE_HW_PARAM_0(onyx_se)));
	if (stage < 2) {
		printf("onyx-touch: stopping after clock vote and SE4 inventory (stage %d)\n", stage);
		return true;
	}
	onyx_geni_select_gpi_mode();
	printf("onyx-touch: GPI checkpoint 3: SE4 selected GPI mode\n");
	if (stage < 3) {
		printf("onyx-touch: stopping before pin mux (stage %d)\n", stage);
		return true;
	}
	if (skip_pins == 1) {
		printf("onyx-touch: GPI checkpoint 4: preserving firmware SPI pin state\n");
	} else {
		/* Configure SPI lines only; never touch GPIO78 (shared with MDP TE/vsync). */
		onyx_gpio_configure(ONYX_PIN_MISO, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
		onyx_gpio_configure(ONYX_PIN_MOSI, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
		onyx_gpio_configure(ONYX_PIN_CLK, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
		onyx_gpio_configure(ONYX_PIN_CS, ONYX_PIN_FUNCTION_SPI, ONYX_PULL_NONE, false);
		printf("onyx-touch: GPI checkpoint 4: SPI pins selected (TE/GPIO78 preserved)\n");
	}
	if (stage < 4) {
		printf("onyx-touch: stopping before GPI/SMMU ownership (stage %d)\n", stage);
		return true;
	}
	if (stage < 5) {
		printf("onyx-touch: GPI ownership withheld after safe firmware handoff (stage %d)\n", stage);
		return true;
	}
	printf("onyx-touch: starting native 19.2 MHz GPI transport for NT38771\n");
	if (!onyx_gpi_prepare()) {
		return false;
	}
	onyx_spi_transfer = onyx_gpi_transfer;
	PE_parse_boot_argn("onyx_touch_reset", &reset, sizeof(reset));
	onyx_nvt_probe(reset == 1);
	if (onyx_gpi_state.transfer_failed) {
		printf("onyx-touch: native GPI SPI failed during probe; falling back to bitbang SPI\n");
		return false;
	}
	onyx_touch_poll_loop(4000);
	return true;
}

static void
onyx_touch_probe_thread(__unused void *parameter, __unused wait_result_t result)
{
	int geni = 0, gpi_probe = 0, gpi = 0, bitbang = 0;
	unsigned start_delay = 0;
	uint64_t bridge_pa = 0;

	PE_parse_boot_argn("onyx_touch_delay", &start_delay, sizeof(start_delay));
	if (start_delay > 120) {
		start_delay = 120;
	}
	if (start_delay > 0) {
		delay_for_interval(start_delay, NSEC_PER_SEC);
	}
	PE_parse_boot_argn("touch_dump", &onyx_touch_dump, sizeof(onyx_touch_dump));
	printf("onyx-touch: NT38771 bring-up (SE4 %#x, delay %u s)\n", ONYX_SE4_PHYS, start_delay);
	if (PE_parse_boot_argn("onyx_touch_shared_pa", &bridge_pa, sizeof(bridge_pa)) && bridge_pa != 0) {
		onyx_touch_bridge_run(bridge_pa);
		return;
	}
	PE_parse_boot_argn("onyx_touch_gpi_probe", &gpi_probe, sizeof(gpi_probe));
	PE_parse_boot_argn("onyx_touch_gpi", &gpi, sizeof(gpi));
	PE_parse_boot_argn("onyx_touch_bitbang", &bitbang, sizeof(bitbang));
	PE_parse_boot_argn("onyx_touch_geni", &geni, sizeof(geni));
	if (gpi_probe == 1) {
		onyx_gpi_probe();
		return;
	}
	if (geni == 1) {
		onyx_touch_run();
		return;
	}
	if (bitbang != 1 && gpi == 1) {
		if (onyx_touch_gpi_run()) {
			return;
		}
		printf("onyx-touch: falling back to bitbang SPI\n");
	}
	onyx_touch_bitbang_run();
}

void
hakios_onyx_touch_init(void)
{
	int ts = 0, probe = 0;
	thread_t thread;

	PE_parse_boot_argn("touchscreen", &ts, sizeof(ts));
	PE_parse_boot_argn("onyx_touch_probe", &probe, sizeof(probe));
	if (ts != 1 && probe != 1) {
		return;
	}
	int prio = MAXPRI_KERNEL;
	PE_parse_boot_argn("touch_prio", &prio, sizeof(prio));
	if (prio < 80 || prio > 97) {
		prio = MAXPRI_KERNEL;
	}
	if (kernel_thread_start_priority(onyx_touch_probe_thread, NULL, prio, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
