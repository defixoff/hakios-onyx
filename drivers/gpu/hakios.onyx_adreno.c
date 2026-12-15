/*
 * Adreno 825 (gen8_6_0, chip_id 0x44030000) bring-up for the Redmi Turbo 4 Pro (onyx, SM8735).
 *
 * Addresses come from the phone's live device tree (onyx-live.dts: qcom,kgsl-3d0@3d00000,
 * qcom,gmu@3d37000, clock-controller@3d90000, clock-controller@3d68024, kgsl-smmu@3da0000,
 * qfprom@221c8000, aop_cmd_db_region@81c60000, gpu_microcode_region@94e9a000); clock offsets
 * from Linux gcc-sm8750.c / gpucc-sm8750.c (verified against onyx-live.dts GDSC offsets);
 * A8XX register and HFI layouts from Linux a8xx_gpu.c / a6xx_gmu.c / a6xx_hfi.c / a6xx.xml /
 * a6xx_gmu.xml.
 *
 * Nothing is touched unless boot-arg adreno=N is passed.
 *   adreno=N           run steps 1..N (see steps[] below)
 *   adreno_only=K      run step K alone
 *   adreno_skip=MASK   skip steps whose bit (1 << step) is set
 *   adreno_pause=MS    delay after each announcement on newest_step (default 2200)
 *   adreno_fine=1      delay before every single register access on newest_step
 *   adreno_speed=N     step 17 perf index (1 = lowest, default 1)
 *   adreno_gmu_chipid=X override GMU_GENERAL_10 chipid (default 0x08060000)
 *   adreno_keep=1      with adreno>=21: keep GPU running and register HakiosGPU service
 *   adreno_dirty=1     with adreno_keep=1: leave GPU in panic-quiesce state on return
 *   gpu=1              autostart GPU (steps 1..21, skip 10..12, keep=1) if fw-gpu/ files exist
 *   gpu_exact=0        do not emit CP_WAIT_FOR_IDLE before end timestamp in submissions
 *   gpu_log=1          log per-submission GPU duration via hakios_tl
 *   adreno_watch=S     keep printing alive heartbeats for S seconds after steps
 *   adreno_return=1    return to xnuloader immediately after steps
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_log_putc(char c);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern void loader_return(void);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static uint32_t last_step, skip_steps, pause_ms = 2200, fine, watch_seconds = 20;
static uint32_t step;
static uint32_t speed_bin;
static uint32_t newest_step;
static char last_write[96] = "nothing written";
static bool quiet;

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}
#define printf say

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- register access ------------------------------------------------------------------------------- */

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

static void
hold(bool single_access)
{
	if (step == newest_step && pause_ms && (!single_access || fine)) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("adreno: step %u: %s\n", step, what);
	hold(false);
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (quiet) {
		return rd(b->base + offset);
	}
	if (step == newest_step) {
		printf("adreno: %u: about to read %s %s at %#x\n", step, b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd(b->base + offset);
	printf("adreno: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	if (!quiet) {
		printf("adreno: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
		snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name,
		    b->phys + offset);
		hold(true);
	}
	wr(b->base + offset, value);
}

static void
put64(struct block *b, const char *name, uint32_t offset, uint64_t value)
{
	put(b, name, offset, (uint32_t)value);
	put(b, name, offset + 4, (uint32_t)(value >> 32));
}

static uint32_t
set(struct block *b, const char *name, uint32_t offset, uint32_t bits)
{
	uint32_t was = get(b, name, offset);

	if ((was & bits) == bits) {
		return was;
	}
	put(b, name, offset, was | bits);
	return get(b, name, offset);
}

static bool
wait_for(struct block *b, uint32_t offset, uint32_t mask, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if ((rd(b->base + offset) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	return (rd(b->base + offset) & mask) == value;
}

/* ---- step 1: GCC clocks and RPMh cmd_db ------------------------------------------------------------- */

static struct block gcc = { "gcc", 0x00100000, 0x80000 };
#define GCC_PLL_VOTE            0x52000         /* bit 15: gpll0 (600 MHz), bit 16: gpll0_div (300 MHz) */
#define GCC_PLL_VOTE_GPU        (1u << 15)
#define GCC_PLL_VOTE_GPU_DIV    (1u << 16)
#define GCC_GPU_CFG_AHB_CBCR    0x71004
#define GCC_QMIP_GPU_AHB_CBCR   0x71008
#define GCC_GPU_GEMNOC_GFX_CBCR 0x71010
#define GCC_DDRSS_GPU_AXI_CBCR  0x71150
#define CBCR_ENABLE             (1u << 0)
#define CBCR_OFF                (1u << 31)

#define CMD_DB_PHYS             0x81c60000UL    /* dt: aop_cmd_db_region@81c60000 */
#define CMD_DB_SIZE             0x20000UL

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

static const struct cmd_db_header *cmd_db;

static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count)
{
	const struct cmd_db_header *db = cmd_db;
	char id[8] = { 0 };

	if (level_count != NULL) {
		*level_count = 0;
	}
	if (db == NULL) {
		db = cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	}
	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			const uint8_t *data = db->data + slave->data_offset + entry[i].offset;
			unsigned count = entry[i].length / 2u;

			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			if ((unsigned)slave->data_offset + entry[i].offset + entry[i].length > CMD_DB_SIZE - 0x1000) {
				count = 0;
			}
			for (unsigned l = 0; levels != NULL && l < count && l < 16; l++) {
				levels[l] = (uint16_t)(data[2 * l] | data[2 * l + 1] << 8);
				if (l > 0 && levels[l] == 0) {
					break;
				}
				*level_count = l + 1;
			}
			return entry[i].address;
		}
	}
	return 0;
}

static void
show_rpmh_resource(const char *name)
{
	uint16_t level[16];
	unsigned count = 0;
	uint32_t address = rpmh_resource(name, level, &count);
	char levels[160];
	int at = 0;

	if (address == 0) {
		printf("adreno: %u: RPMh has no \"%s\"\n", step, name);
		return;
	}
	levels[0] = 0;
	for (unsigned l = 0; l < count && at < (int)sizeof(levels) - 8; l++) {
		at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", level[l]);
	}
	printf("adreno: %u: RPMh has \"%s\" at %#x; levels:%s\n", step, name, address, levels);
}

static bool
step_outside(void)
{
	announce("read the GPU's clocks in the global clock controller (0x100000)");
	get(&gcc, "pll votes", GCC_PLL_VOTE);
	get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	get(&gcc, "qmip_gpu_ahb", GCC_QMIP_GPU_AHB_CBCR);
	get(&gcc, "gpu_gemnoc_gfx", GCC_GPU_GEMNOC_GFX_CBCR);
	get(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR);

	announce("look up the GPU's supply rails and BCMs in cmd_db (0x81c60000)");
	show_rpmh_resource("gfx.lvl");
	show_rpmh_resource("cx.lvl");
	show_rpmh_resource("mx.lvl");
	show_rpmh_resource("gmxc.lvl");
	show_rpmh_resource("gbx.lvl");
	show_rpmh_resource("SH0");
	show_rpmh_resource("MC0");
	show_rpmh_resource("ACV");
	show_rpmh_resource("CN0");
	return true;
}

/* ---- step 2: the fuses ------------------------------------------------------------------------------- */

/* dt: qfprom@221c8000 (0x1000), cell gpu_speed_bin@138 <0x138 0x02> bits <0x00 0x09> */
static struct block qfprom = { "qfprom", 0x221c8000, 0x1000 };
#define QFPROM_GPU_SPEED_BIN    0x138

static bool
step_fuses(void)
{
	uint32_t bin;

	announce("read the GPU's speed bin fuse at 0x221c8138");
	bin = get(&qfprom, "speed bin", QFPROM_GPU_SPEED_BIN) & 0x1ff;
	speed_bin = bin;
	printf("adreno: %u: speed bin %#x (%u); DTS bins are 0x0, 0xd8, 0xf2\n", step, bin, bin);
	return true;
}

/* ---- step 3: the GPU's clock controller -------------------------------------------------------------- */

/* dt: clock-controller@3d90000 (qcom,tuna-gpucc, 0x9800); offsets verified against gpucc-sm8750.c */
static struct block gpucc = { "gpucc", 0x03d90000, 0xa000 };
static struct block gx_clkctl = { "gx_clkctl", 0x03d68000, 0x1000 };    /* dt: 0x3d68024 */
#define GX_CLKCTL_GDSCR         0x0024

#define GPUCC_PLL0_MODE         0x0000
#define GPUCC_SMMU_VOTE_CBCR    0x7000
#define GPUCC_GX_BCR            0x905c
#define GPUCC_GX_GMU_CBCR       0x9060
#define GPUCC_GX_AHB_FF_CBCR    0x9064
#define GPUCC_CX_GDSCR          0x9080
#define GPUCC_CX_HW_CTRL        0x9094
#define GPUCC_AHB_CBCR          0x90bc
#define GPUCC_CX_GMU_CBCR       0x90d4
#define GPUCC_CXO_CBCR          0x90e4
#define GPUCC_HUB_CX_INT_CBCR   0x90e8
#define GPUCC_MEMNOC_GFX_CBCR   0x90f4
#define GPUCC_GMU_RCGR          0x9318
#define GPUCC_CB_CBCR           0x93a4
#define GPUCC_HUB_AON_CBCR      0x93e8
#define GPUCC_HUB_RCGR          0x93ec
#define GPUCC_HUB_DIV           0x942c

#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_HW_CONTROL         (1u << 1)
#define GDSC_POWER_ON           (1u << 31)

static bool
step_gpucc(void)
{
	announce("make sure the clock of the GPU clock controller's registers runs (gcc_gpu_cfg_ahb)");
	if ((set(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR, CBCR_ENABLE) & CBCR_OFF) &&
	    !wait_for(&gcc, GCC_GPU_CFG_AHB_CBCR, CBCR_OFF, 0, 10)) {
		printf("adreno: %u: gpu_cfg_ahb stays off (%#x)\n", step, rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}

	announce("read the GPU's clock controller (0x3d90000) and gx_clkctl (0x3d68024) as left by ABL");
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	get(&gpucc, "gx_bcr", GPUCC_GX_BCR);
	get(&gx_clkctl, "gx_clkctl_gdscr", GX_CLKCTL_GDSCR);
	get(&gx_clkctl, "gx_clkctl_+4", GX_CLKCTL_GDSCR + 4);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 l_val", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "gmu_clk_src cmd", GPUCC_GMU_RCGR);
	get(&gpucc, "gmu_clk_src cfg", GPUCC_GMU_RCGR + 4);
	get(&gpucc, "hub_clk_src cmd", GPUCC_HUB_RCGR);
	get(&gpucc, "hub_clk_src cfg", GPUCC_HUB_RCGR + 4);
	get(&gpucc, "hub_div", GPUCC_HUB_DIV);
	get(&gpucc, "gx_gmu", GPUCC_GX_GMU_CBCR);
	get(&gpucc, "ahb", GPUCC_AHB_CBCR);
	get(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	get(&gpucc, "cxo", GPUCC_CXO_CBCR);
	get(&gpucc, "cb", GPUCC_CB_CBCR);
	get(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR);
	get(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	get(&gpucc, "memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR);
	get(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR);
	return true;
}

/* ---- step 4: CX power --------------------------------------------------------------------------------- */

static bool
gpucc_answers(void)
{
	need(&gcc);
	need(&gpucc);
	if (rd(gcc.base + GCC_GPU_CFG_AHB_CBCR) & CBCR_OFF) {
		printf("adreno: %u: gpu_cfg_ahb is off (%#x): step 3\n", step, rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}
	return true;
}

static bool
cx_is_on(void)
{
	return (rd(gpucc.base + GPUCC_CX_GDSCR) | rd(gpucc.base + GPUCC_CX_HW_CTRL)) & GDSC_POWER_ON;
}

static void stale_stop(void);

static bool
step_cx_power(void)
{
	uint32_t gdscr;

	if (!gpucc_answers()) {
		return false;
	}
	announce("switch the CX half of the GPU block on (gpu_cc_cx_gdsc at 0x3d99080)");
	gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (cx_is_on()) {
		printf("adreno: %u: CX is on already; stopping stale state first\n", step);
		stale_stop();
		if (cx_is_on()) {
			printf("adreno: %u: CX stays on: going on with it as it is\n", step);
			return true;
		}
		gdscr = rd(gpucc.base + GPUCC_CX_GDSCR);
	}
	if (gdscr & GDSC_HW_CONTROL) {
		printf("adreno: %u: cx_gdsc is under HW control\n", step);
		return false;
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	for (int i = 0; i < 500 && !cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (!cx_is_on()) {
		printf("adreno: %u: CX does not come on\n", step);
		return false;
	}
	printf("adreno: %u: CX is on\n", step);
	need(&gx_clkctl);
	if (get(&gx_clkctl, "gx_clkctl_gdscr", GX_CLKCTL_GDSCR) & GDSC_POWER_ON) {
		printf("adreno: %u: GX has power already; left on by an earlier kernel\n", step);
		return false;
	}
	return true;
}

/* ---- step 5: clocks ------------------------------------------------------------------------------------ */

#define RCG_UPDATE              (1u << 0)
#define RCG_SOURCE_MASK         0x371fu
#define RCG_GPLL0(twice)        (5u << 8 | ((twice) - 1))       /* source 5: gpll0_out_main (600 MHz) */
#define RCG_GPLL0_DIV(twice)    (6u << 8 | ((twice) - 1))       /* source 6: gpll0_out_main_div (300 MHz) */

static bool
clock_on(struct block *b, const char *name, uint32_t cbcr, bool must)
{
	if (!(set(b, name, cbcr, CBCR_ENABLE) & CBCR_OFF) || wait_for(b, cbcr, CBCR_OFF, 0, 10)) {
		return true;
	}
	printf("adreno: %u: %s %s stays off (%#x)%s\n", step, b->name, name, rd(b->base + cbcr),
	    must ? "" : "; continuing");
	return !must;
}

static bool
clock_source(const char *name, uint32_t rcgr, uint32_t source)
{
	uint32_t was = get(&gpucc, name, rcgr + 4);

	if ((was & RCG_SOURCE_MASK) == source) {
		return true;
	}
	put(&gpucc, name, rcgr + 4, (was & ~RCG_SOURCE_MASK) | source);
	put(&gpucc, name, rcgr, rd(gpucc.base + rcgr) | RCG_UPDATE);
	if (!wait_for(&gpucc, rcgr, RCG_UPDATE, 0, 10)) {
		printf("adreno: %u: %s does not update (cmd %#x)\n", step, name, rd(gpucc.base + rcgr));
		return false;
	}
	get(&gpucc, name, rcgr + 4);
	return true;
}

static bool
step_clocks(void)
{
	if (!gpucc_answers() || !cx_is_on()) {
		return false;
	}
	announce("in gcc: vote for gpll0 (600 MHz) and gpll0_div (300 MHz); turn on bus and memory clocks");
	set(&gcc, "pll votes", GCC_PLL_VOTE, GCC_PLL_VOTE_GPU | GCC_PLL_VOTE_GPU_DIV);
	if (!clock_on(&gcc, "qmip_gpu_ahb", GCC_QMIP_GPU_AHB_CBCR, false) ||
	    !clock_on(&gcc, "gpu_gemnoc_gfx", GCC_GPU_GEMNOC_GFX_CBCR, false) ||
	    !clock_on(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, false)) {
		return false;
	}

	uint32_t hub_mhz = 600;
	PE_parse_boot_argn("gpu_hub_mhz", &hub_mhz, sizeof(hub_mhz));
	uint32_t hub_rcg = (hub_mhz >= 600) ? RCG_GPLL0(2) : ((hub_mhz >= 400) ? RCG_GPLL0(3) : RCG_GPLL0(2));
	uint32_t hub_div = (hub_mhz >= 400) ? 0u : 1u;
	announce("in gpucc: set gmu_clk_src to 200 MHz and hub_clk");
	if (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3)) ||
	    !clock_source("hub_clk_src", GPUCC_HUB_RCGR, hub_rcg)) {
		return false;
	}
	put(&gpucc, "hub_div", GPUCC_HUB_DIV, hub_div);
	printf("adreno: %u: hub_clk configured: target=%u MHz (rcg=%#x hub_div=%u)\n", step, hub_mhz, hub_rcg, hub_div);

	announce("in gpucc: turn on the clocks of the GMU, hub and SMMU");
	if (!clock_on(&gpucc, "cb", GPUCC_CB_CBCR, false) ||
	    !clock_on(&gpucc, "cxo", GPUCC_CXO_CBCR, true) ||
	    !clock_on(&gpucc, "ahb", GPUCC_AHB_CBCR, false) ||
	    !clock_on(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR, false) ||
	    !clock_on(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR, false) ||
	    !clock_on(&gpucc, "memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR, false) ||
	    !clock_on(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||
	    !clock_on(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {
		return false;
	}
	clock_on(&gpucc, "rscc_xo_aon", 0x9004, false);
	clock_on(&gpucc, "cbcr_90c0", 0x90c0, false);
	clock_on(&gpucc, "cbcr_90c4", 0x90c4, false);
	clock_on(&gpucc, "cbcr_90c8", 0x90c8, false);
	clock_on(&gpucc, "sleep", 0x90cc, false);
	clock_on(&gpucc, "cbcr_90d0", 0x90d0, false);
	clock_on(&gpucc, "cx_accu_shift", 0x910c, false);
	clock_on(&gpucc, "rscc_hub_aon", 0x93a8, false);
	return true;
}

static bool
cx_ready(void)
{
	return gpucc_answers() && cx_is_on();
}

/* ---- step 6: the first words from the GPU block (A8XX) --------------------------------------------- */

/*
 * dt: qcom,gmu@3d37000 (reg <0x3d37000 0x68000>).
 * Linux's a6xx_gmu.xml offsets are in 32-bit words from GPU base 0x3d00000:
 * physical = 0x3d00000 + 4 * word, offset in gmu = 4 * word - 0x37000.
 */
static struct block gmu = { "gmu", 0x03d37000, 0x68000 };
#define GMU_WORD(n)                     (4u * (n) - 0x37000u)
#define GMU_ITCM                        GMU_WORD(0x1b400)
#define GMU_DTCM                        GMU_WORD(0x1c400)
#define GMU_DTCM_VERSIONS               GMU_WORD(0x1c400 + 0xff8)
#define GMU_ICACHE_CONFIG               GMU_WORD(0x1f400)
#define GMU_DCACHE_CONFIG               GMU_WORD(0x1f401)
#define GMU_SYS_BUS_CONFIG              GMU_WORD(0x1f40f)
#define GMU_MRC_GBIF_QOS_CTRL           GMU_WORD(0x1f50b)
#define A8XX_GMU_PWR_COL_KEEPALIVE      GMU_WORD(0x1f7e4)
#define A8XX_GMU_PWR_CLK_STATUS         GMU_WORD(0x1f7e8)
#define A8XX_GMU_RPMH_POWER_STATE       GMU_WORD(0x1f7e9)
#define A8XX_GMU_CX_FAL_INTF            GMU_WORD(0x1f7ec)
#define A8XX_GMU_CX_FALNEXT_INTF        GMU_WORD(0x1f7ed)
#define GMU_CM3_SYSRESET                GMU_WORD(0x1f800)
#define GMU_CM3_BOOT_CONFIG             GMU_WORD(0x1f801)
#define GMU_CM3_FW_INIT_RESULT          GMU_WORD(0x1f81c)
#define GMU_CM3_CFG                     GMU_WORD(0x1f82d)
#define A8XX_GMU_ALWAYS_ON_COUNTER_L    GMU_WORD(0x1f840)
#define A8XX_GMU_ALWAYS_ON_COUNTER_H    GMU_WORD(0x1f841)
#define GMU_RPMH_CTRL                   GMU_WORD(0x1f8e8)
#define GMU_HFI_CTRL_STATUS             GMU_WORD(0x1f980)
#define GMU_HFI_VERSION_INFO            GMU_WORD(0x1f981)
#define GMU_HFI_QTBL_INFO               GMU_WORD(0x1f984)
#define GMU_HFI_QTBL_ADDR               GMU_WORD(0x1f985)
#define GMU_HFI_CTRL_INIT               GMU_WORD(0x1f986)
#define GMU_GMU2HOST_INTR_CLR           GMU_WORD(0x1f991)
#define GMU_GMU2HOST_INTR_INFO          GMU_WORD(0x1f992)
#define GMU_HOST2GMU_INTR_SET           GMU_WORD(0x1f994)
#define A8XX_GMU_GENERAL_7              GMU_WORD(0x1f9c7)
#define A8XX_GMU_GENERAL_8              GMU_WORD(0x1f9c8)
#define A8XX_GMU_GENERAL_9              GMU_WORD(0x1f9c9)
#define A8XX_GMU_GENERAL_10             GMU_WORD(0x1f9ca)
#define GMU_AO_HOST_INTERRUPT_CLR       GMU_WORD(0x23b04)
#define GMU_AO_HOST_INTERRUPT_STATUS    GMU_WORD(0x23b05)
#define GMU_AO_HOST_INTERRUPT_MASK      GMU_WORD(0x23b06)
#define GMU_RSCC_CONTROL_REQ            GMU_WORD(0x23b07)
#define GMU_RSCC_CONTROL_ACK            GMU_WORD(0x23b08)
#define GMU_AO_GPU_CX_BUSY_STATUS       GMU_WORD(0x23b0c)
#define GMU_AO_AHB_FENCE_CTRL           GMU_WORD(0x23b10)
#define GMU_AHB_FENCE_RANGE_0           GMU_WORD(0x23b11)
#define GMU_AHB_FENCE_STATUS            GMU_WORD(0x23b13)
#define GMU_AHB_FENCE_STATUS_CLR        GMU_WORD(0x23b14)

static struct block gbif = { "gbif", 0x03d00000 + 4 * 0x3c00, 0x1000 };
#define GBIF_CX_CONFIG          (4 * 0x00)
#define GBIF_SCACHE_CNTL0       (4 * 0x01)
#define GBIF_SCACHE_CNTL1       (4 * 0x02)
#define GBIF_QSB_SIDE0          (4 * 0x03)
#define GBIF_QSB_SIDE1          (4 * 0x04)
#define GBIF_QSB_SIDE2          (4 * 0x05)
#define GBIF_QSB_SIDE3          (4 * 0x06)
#define GBIF_HALT               (4 * 0x45)
#define GBIF_HALT_ACK           (4 * 0x46)

/*
 * SM8735 (tuna) LLCC broadcast registers (dt: cache-controller@24800000):
 *   llcc_broadcast_or_base  = 0x26800000
 *   llcc_broadcast_and_base = 0x26c00000
 *   SCID 9 = LLCC_GPU, SCID 11 = LLCC_GPUHTW
 */
static struct block llcc_bcast_or  = { "llcc_or",  0x26800000, 0x20000 };
static struct block llcc_bcast_and = { "llcc_and", 0x26c00000, 0x20000 };
#define LLCC_TRP_ACT_CTRLn(n)          ((n) * 0x1000u)
#define LLCC_TRP_STATUSn(n)            (4u + (n) * 0x1000u)
#define LLCC_ACT_CTRL_ACT_TRIG         (1u << 0)
#define LLCC_ACT_CTRL_OPCODE_ACTIVATE  (1u << 1)
#define LLCC_STATUS_ACT_COMPLETE       (1u << 0)
#define LLCC_SCID_GPU                  9u
#define LLCC_SCID_GPUHTW               11u
static bool llcc_active;

static bool
llcc_activate_slice(uint32_t scid)
{
	need(&llcc_bcast_or);
	need(&llcc_bcast_and);
	uint32_t st = rd(llcc_bcast_and.base + LLCC_TRP_STATUSn(scid));
	if (st == 0xffffffffu) {
		printf("adreno: LLCC scid=%u unreadable (%#x); skipping\n", scid, st);
		return false;
	}
	if ((st & LLCC_STATUS_ACT_COMPLETE) == 0) {
		wr(llcc_bcast_or.base + LLCC_TRP_ACT_CTRLn(scid), LLCC_ACT_CTRL_OPCODE_ACTIVATE);
		wr(llcc_bcast_or.base + LLCC_TRP_ACT_CTRLn(scid), LLCC_ACT_CTRL_OPCODE_ACTIVATE | LLCC_ACT_CTRL_ACT_TRIG);
		for (int i = 0; i < 50; i++) {
			st = rd(llcc_bcast_and.base + LLCC_TRP_STATUSn(scid));
			if (st & LLCC_STATUS_ACT_COMPLETE) {
				break;
			}
			sleep_us(100);
		}
	}
	return (st & LLCC_STATUS_ACT_COMPLETE) != 0;
}

static void
llcc_setup_gpu(void)
{
	uint32_t enable = 1;
	PE_parse_boot_argn("gpu_llcc", &enable, sizeof(enable));
	if (!enable) {
		return;
	}
	bool gpu_ok = llcc_activate_slice(LLCC_SCID_GPU);
	bool htw_ok = llcc_activate_slice(LLCC_SCID_GPUHTW);
	if (gpu_ok) {
		/* A8XX (gen8) GBIF SCACHE_CNTL uses 6-bit SCID fields (Linux a8xx_llc_activate):
		 * CNTL1: [5:0], [11:6], [17:12], [23:18], [29:24]
		 * CNTL0: [15:10], [21:16], [27:22] | BIT(8)
		 */
		uint32_t scid = LLCC_SCID_GPU & 0x3fu;
		uint32_t cntl1 = (scid << 0) | (scid << 6) | (scid << 12) |
		    (scid << 18) | (scid << 24);
		uint32_t cntl0 = (scid << 10) | (scid << 16) | (scid << 22) | (1u << 8);
		put(&gbif, "scache_cntl1", GBIF_SCACHE_CNTL1, cntl1);
		put(&gbif, "scache_cntl0", GBIF_SCACHE_CNTL0, cntl0);
		llcc_active = true;
		printf("adreno: LLCC activated (a8xx 6-bit SCID, gpu=%u htw=%u scache_cntl0=%#x scache_cntl1=%#x)\n",
		    gpu_ok ? 1 : 0, htw_ok ? 1 : 0, cntl0, cntl1);
	} else {
		printf("adreno: LLCC slice activation failed (gpu=%u htw=%u); leaving GBIF scache off\n",
		    gpu_ok ? 1 : 0, htw_ok ? 1 : 0);
	}
}

static struct block cx_misc = { "cx_misc", 0x03d9e000, 0x2000 };
#define CX_MISC_TCM_RET_CNTL            (4 * 0x0039)
#define CX_MISC_GFX_PWR_CLK_STATUS      (4 * 0x0083)
#define CX_MISC_SLICE_ENABLE_FINAL      (4 * 0x0087)
#define CX_MISC_SW_FUSE_VALUE           (4 * 0x0400)

static bool
step_first_words(void)
{
	uint64_t start, nanos;
	uint32_t before, hz;

	if (!cx_ready()) {
		return false;
	}
	announce("read A8XX GMU registers (0x3d37000..): first words from the GPU block");
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	get(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG);
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "cm3_cfg", GMU_CM3_CFG);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	get(&gmu, "general_7", A8XX_GMU_GENERAL_7);
	get(&gmu, "general_10", A8XX_GMU_GENERAL_10);
	get(&gmu, "rpmh_power_state", A8XX_GMU_RPMH_POWER_STATE);
	get(&gmu, "pwr_clk_status", A8XX_GMU_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
	get(&gmu, "always_on_counter_h", A8XX_GMU_ALWAYS_ON_COUNTER_H);
	get(&gmu, "always_on_counter_l", A8XX_GMU_ALWAYS_ON_COUNTER_L);
	start = mach_absolute_time();
	before = rd(gmu.base + A8XX_GMU_ALWAYS_ON_COUNTER_L);
	sleep_ms(10);
	hz = rd(gmu.base + A8XX_GMU_ALWAYS_ON_COUNTER_L) - before;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	hz = nanos ? (uint32_t)((uint64_t)hz * NSEC_PER_SEC / nanos) : 0;
	printf("adreno: %u: the GMU's counter counts at %u Hz: %s\n", step, hz, hz > 18000000 && hz < 20500000 ?
	    "the 19.2 MHz crystal: THE GPU BLOCK IS ALIVE" : "not 19.2 MHz");
	for (uint32_t i = 0; i < 5; i++) {
		get(&gmu, "dtcm version", GMU_DTCM_VERSIONS + 4 * i);
	}

	announce("read GBIF (0x3d0f000) and CX_MISC (0x3d9e000)");
	get(&gbif, "cx_config", GBIF_CX_CONFIG);
	get(&gbif, "scache_cntl0", GBIF_SCACHE_CNTL0);
	get(&gbif, "halt", GBIF_HALT);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	get(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL);
	get(&cx_misc, "gfx_pwr_clk_status", CX_MISC_GFX_PWR_CLK_STATUS);
	get(&cx_misc, "slice_enable_final", CX_MISC_SLICE_ENABLE_FINAL);
	get(&cx_misc, "sw_fuse_value", CX_MISC_SW_FUSE_VALUE);
	return true;
}

/* ---- step 7: the GMU's channel to RPMh (RSCC at 0x3d50000) ------------------------------------------ */

static struct block rscc = { "rscc", 0x03d50000, 0x10000 };
#define RSCC_RSC_STATUS0_DRV0   (4 * 0x0004)
#define RSCC_SEQ_BUSY_DRV0      (4 * 0x0101)
#define RSCC_TCS0_DRV0_STATUS   (4 * 0x034a)    /* A8XX: seqmem_off = 4 words from 0x346 */
#define RSCC_ASLEEP             (1u << 16)

static bool
step_rscc(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the GMU's RPMh channel (rscc at 0x3d50000)");
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "tcs0_drv0_status (0x346)", 4 * 0x346);
	get(&rscc, "tcs0_drv0_status (0x34a)", RSCC_TCS0_DRV0_STATUS);
	get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
	return true;
}

/* ---- steps 8 and 9: the SMMU (0x3da0000, 0x40000) --------------------------------------------------- */

static struct block smmu = { "smmu", 0x03da0000, 0x40000 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_IDR2               0x028
#define SMMU_IDR7               0x03c
#define SMMU_SGFSR              0x048
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CB_SCTLR           0x00
#define SMMU_SACR               0x010
#define SMMU_TLBIALLNSNH        0x068
#define SMMU_TLBIALLH           0x06c
#define SMMU_TLBGSYNC           0x070
#define SMMU_TLBGSTATUS         0x074
#define SMMU_CB_ACTLR           0x04
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TCR             0x30
#define SMMU_CB_FSR             0x58

static uint32_t smmu_page, smmu_pages, smmu_contexts, smmu_matches;

static bool
smmu_layout(void)
{
	uint32_t idr0 = get(&smmu, "idr0", SMMU_IDR0), idr1 = get(&smmu, "idr1", SMMU_IDR1);

	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	smmu_contexts = idr1 & 0xff;
	smmu_matches = idr0 & 0xff;
	printf("adreno: %u: SMMU: %u stream matches, %u contexts, %u pages of %#x (total %#x, DT %#x)\n", step,
	    smmu_matches, smmu_contexts, smmu_pages, smmu_page, 2 * smmu_pages * smmu_page, smmu.size);
	if (2 * smmu_pages * smmu_page > smmu.size || smmu_contexts == 0) {
		return false;
	}
	return true;
}

static bool
step_smmu(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the GPU SMMU ID registers and stream table (0x3da0000)");
	if (!smmu_layout()) {
		return false;
	}
	get(&smmu, "idr2", SMMU_IDR2);
	get(&smmu, "idr7", SMMU_IDR7);
	get(&smmu, "scr0", SMMU_SCR0);
	get(&smmu, "sgfsr", SMMU_SGFSR);
	for (uint32_t i = 0; i < smmu_matches && i < 16; i++) {
		get(&smmu, "smr", SMMU_SMR(i));
		get(&smmu, "s2cr", SMMU_S2CR(i));
	}
	for (uint32_t i = 0; i < smmu_contexts && i < 16; i++) {
		get(&smmu, "cbar", smmu_page + SMMU_CBAR(i));
	}
	return true;
}

static bool
step_smmu_context(void)
{
	uint32_t context;

	if (!cx_ready()) {
		return false;
	}
	announce("read translation context 0 of the SMMU");
	if (!smmu_layout()) {
		return false;
	}
	context = smmu_pages * smmu_page;
	get(&smmu, "cb0 sctlr", context + SMMU_CB_SCTLR);
	get(&smmu, "cb0 ttbr0, low", context + SMMU_CB_TTBR0);
	get(&smmu, "cb0 ttbr0, high", context + SMMU_CB_TTBR0 + 4);
	get(&smmu, "cb0 tcr", context + SMMU_CB_TCR);
	get(&smmu, "cb0 fsr", context + SMMU_CB_FSR);
	return true;
}

/* ---- step 10: the GMU's memory ----------------------------------------------------------------------- */

static bool
step_gmu_memory(void)
{
	static const uint32_t pattern[2] = { 0x600d0001, 0x0a110002 };
	uint32_t was[2], back[2];

	if (!cx_ready()) {
		return false;
	}
	announce("hold the GMU CM3 in reset, write two words into DTCM, read back");
	if ((get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT) & 0x1ff) == 0x100) {
		printf("adreno: %u: GMU firmware already running: skipping DTCM test\n", step);
		return false;
	}
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	for (int i = 0; i < 2; i++) {
		was[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, pattern[i]);
	}
	for (int i = 0; i < 2; i++) {
		back[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, was[i]);
	}
	printf("adreno: %u: GMU DTCM %s\n", step, back[0] == pattern[0] && back[1] == pattern[1] ?
	    "TAKES WHAT IS WRITTEN" : "does not hold what was written");
	return back[0] == pattern[0] && back[1] == pattern[1];
}

/* ---- SMMU page tables -------------------------------------------------------------------------------- */

#define PTE_BLOCK               1ull
#define PTE_TABLE               3ull
#define PTE_PAGE                3ull
#define SMMU_BLOCK_SIZE         (2ull << 20)
#define SMMU_BLOCK_MASK         (SMMU_BLOCK_SIZE - 1ull)
#define PTE_CACHED              (1ull << 2)
#define PTE_UNPRIVILEGED        (1ull << 6)
#define PTE_READ_ONLY           (1ull << 7)
#define PTE_SHARED              (2ull << 8)
#define PTE_ACCESSED            (1ull << 10)
#define PTE_NOT_GLOBAL          (1ull << 11)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_GMU                 (PTE_SHARED | PTE_ACCESSED | PTE_NOT_GLOBAL)
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)

#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_STREAM_MASK        0u
#define SMMU_ACTLR_ONYX         0x32bu
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8)
#define SMMU_SCTLR_SERVE_AFTER_FAULT (1u << 8)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe

static void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

static void
to_memory(vm_offset_t start, vm_size_t size)
{
	for (vm_offset_t line = start & ~(vm_offset_t)63; line < start + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	settle();
}

static void
clean_to_memory(vm_offset_t start, vm_size_t size)
{
	for (vm_offset_t line = start & ~(vm_offset_t)63; line < start + size; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	settle();
}

#define SPACE_TABLES 1024

struct gpu_space {
	const char *name;
	uint32_t context, control, table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;
	} tables[SPACE_TABLES];
	uint64_t *last_entry, *last_table;
	uint32_t last_changed;
};

static uint64_t *
space_new_table(struct gpu_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		spare_left = PAGE_SIZE / 4096;
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096 * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	space->tables[space->table_count++].table = table;
	return table;
}

static void
space_changed(struct gpu_space *space, const uint64_t *entry)
{
	if ((uintptr_t)entry - (uintptr_t)space->tables[space->last_changed].table < 4096) {
		space->tables[space->last_changed].changed = true;
		return;
	}
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096) {
			space->tables[i].changed = true;
			space->last_changed = i;
			return;
		}
	}
}

static void
space_commit(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			clean_to_memory((vm_offset_t)space->tables[i].table, 4096);
			space->tables[i].changed = false;
		}
	}
}

static uint64_t *
space_next(struct gpu_space *space, uint64_t *entry)
{
	uint64_t *table;

	if ((*entry & 3) == PTE_BLOCK) {
		return NULL;
	}
	if ((*entry & 3) == PTE_TABLE) {
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (*entry & PTE_ADDRESS)) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	table = space_new_table(space);
	if (table != NULL) {
		*entry = kvtophys((vm_offset_t)table) | PTE_TABLE;
		space_changed(space, entry);
	}
	return table;
}

static bool
space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	uint64_t *level2, *level3;

	if (address >> 39 || (space->root == NULL && (space->root = space_new_table(space)) == NULL)) {
		return false;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff]);
	if (level2 == NULL) {
		return false;
	}
	if (space->last_entry == &level2[address >> 21 & 0x1ff]) {
		level3 = space->last_table;
	} else {
		level3 = space_next(space, &level2[address >> 21 & 0x1ff]);
		space->last_entry = &level2[address >> 21 & 0x1ff];
		space->last_table = level3;
	}
	if (level3 == NULL) {
		space->last_entry = NULL;
		return false;
	}
	level3[address >> 12 & 0x1ff] = phys == 0 && attributes == 0 ? 0 : phys | attributes | PTE_PAGE;
	space_changed(space, level3);
	return true;
}

static bool
space_map_block(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	uint64_t *level2;

	if (address >> 39 || (address & SMMU_BLOCK_MASK) || (phys & SMMU_BLOCK_MASK)) {
		return false;
	}
	if (space->root == NULL && (space->root = space_new_table(space)) == NULL) {
		return false;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff]);
	if (level2 == NULL) {
		return false;
	}
	uint64_t *l2e = &level2[address >> 21 & 0x1ff];
	if ((*l2e & 3) == PTE_TABLE) {
		return false;
	}
	if (space->last_entry == l2e) {
		space->last_entry = NULL;
		space->last_table = NULL;
	}
	*l2e = (phys == 0 && attributes == 0) ? 0 : (phys | attributes | PTE_BLOCK);
	space_changed(space, level2);
	return true;
}

static bool
space_is_block(struct gpu_space *space, uint64_t address)
{
	if (space->root == NULL || (address >> 39)) {
		return false;
	}
	uint64_t l1e = space->root[address >> 30 & 0x1ff];
	if ((l1e & 3) != PTE_TABLE) {
		return false;
	}
	uint64_t *level2 = NULL;
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].phys == (l1e & PTE_ADDRESS)) {
			level2 = space->tables[i].table;
			break;
		}
	}
	if (level2 == NULL) {
		return false;
	}
	return (level2[address >> 21 & 0x1ff] & 3) == PTE_BLOCK;
}

struct gpu_block {
	uint64_t address;
	uint32_t size;
	vm_offset_t memory;
};

static bool
block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes)
{
	block->address = address;
	block->size = (size + 4095) & ~4095u;
	if (kmem_alloc(kernel_map, &block->memory, round_page(block->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (!space_map(space, address + offset, kvtophys(block->memory + offset), attributes)) {
			return false;
		}
	}
	to_memory(block->memory, block->size);
	printf("adreno: %u: %s sees %#llx..%#llx (%#llx)\n", step, space->name, address,
	    address + block->size - 1, kvtophys(block->memory));
	return true;
}

static vm_offset_t
block_uncached(const struct gpu_block *block)
{
	uint64_t phys = kvtophys(block->memory);

	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (kvtophys(block->memory + offset) != phys + offset) {
			return 0;
		}
	}
	return ml_io_map_wcomb(phys, block->size);
}

static uint32_t
smmu_context(const struct gpu_space *space)
{
	return (smmu_pages + space->context) * smmu_page;
}

static bool
space_faulted(const struct gpu_space *space)
{
	uint32_t context = smmu_context(space), status = rd(smmu.base + context + SMMU_CB_FSR);

	if ((status & SMMU_FSR_ALL) == 0) {
		return false;
	}
	printf("adreno: %u: SMMU FAULT on %s: fsr %#x, far %#llx, fsynr0 %#x\n", step, space->name, status,
	    (uint64_t)rd(smmu.base + context + SMMU_CB_FAR + 4) << 32 | rd(smmu.base + context + SMMU_CB_FAR),
	    rd(smmu.base + context + SMMU_CB_FSYNR0));
	return true;
}

static bool
space_on(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	uint32_t context = smmu_context(space);
	uint64_t root = space->tables[0].phys | (uint64_t)space->context << 48;

	for (uint32_t i = 0; i < space->table_count; i++) {
		to_memory((vm_offset_t)space->tables[i].table, 4096);
	}
	static bool smmu_reset_done;
	if (!smmu_reset_done) {
		uint32_t sacr = get(&smmu, "sacr", SMMU_SACR);
		put(&smmu, "sacr", SMMU_SACR, (sacr & ~(1u << 26)) | (1u << 8) | (1u << 10));
		put(&smmu, "tlbiallnsnh", SMMU_TLBIALLNSNH, 0);
		put(&smmu, "tlbiallh", SMMU_TLBIALLH, 0);
		put(&smmu, "tlbgsync", SMMU_TLBGSYNC, 0);
		wait_for(&smmu, SMMU_TLBGSTATUS, 1, 0, 100);
		uint32_t scr0 = (get(&smmu, "scr0", SMMU_SCR0) & ~1u) | (1u << 1) | (1u << 2) | (1u << 4) |
		    (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12);
		put(&smmu, "scr0", SMMU_SCR0, scr0);
		smmu_reset_done = true;
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, 0);
	put(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	put(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	put(&smmu, "cb actlr", context + SMMU_CB_ACTLR, SMMU_ACTLR_ONYX);
	put(&smmu, "cb tcr2", context + SMMU_CB_TCR2, SMMU_TCR2);
	put(&smmu, "cb tcr", context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&smmu, "cb ttbr0 lo", context + SMMU_CB_TTBR0, (uint32_t)root);
	put(&smmu, "cb ttbr0 hi", context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	put(&smmu, "cb ttbr1 lo", context + SMMU_CB_TTBR1, 0);
	put(&smmu, "cb ttbr1 hi", context + SMMU_CB_TTBR1 + 4, 0);
	put(&smmu, "cb mair0", context + SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&smmu, "cb mair1", context + SMMU_CB_MAIR1, 0);
	put(&smmu, "cb fsr", context + SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, space->context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		return false;
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context ||
	    !(get(&smmu, "cb sctlr", context + SMMU_CB_SCTLR) & 1)) {
		printf("adreno: %u: SMMU rejected context %u\n", step, space->context);
		return false;
	}
	return true;
}

static void
space_off(struct gpu_space *space, uint32_t match)
{
	put(&smmu, "smr", SMMU_SMR(match), 0);
	put(&smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
	put(&smmu, "cb sctlr", smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/* ---- step 11: TrustZone ------------------------------------------------------------------------------ */

#define SCM_FAST                (1ull << 31)
#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, cmd)  ((uint64_t)(service) << 8 | (cmd))
#define SCM_IS_CALL_AVAILABLE   SCM_CALL(6, 1)
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_PAS_IS_SUPPORTED    SCM_CALL(2, 7)
#define SCM_GPU_INIT_REGS       SCM_CALL(0x28, 1)
#define SCM_ONE_VALUE           1
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)
#define SCM_THREE_VALUES        3
#define SCM_INTERRUPTED         1
#define PAS_GPU                 13

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer)
{
	uint64_t session = 0;

	printf("adreno: %u: SMC %s: fn %#llx args %#llx %#llx %#llx\n", step, what, function, first, second, third);
	snprintf(last_write, sizeof(last_write), "step %u SMC %#llx(%#llx, %#llx)", step, function, first, second);
	hold(true);
	for (int i = 0; i < 100; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			printf("adreno: %u: TrustZone returns %d, answer %#llx\n", step, (int32_t)x0, x1);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	return -1;
}

static bool
step_trustzone(void)
{
	uint64_t answer = 0, how = SCM_FAST | SCM_64 | SCM_SIP;

	announce("ask TrustZone if PAS calls and GPU PAS 13 are supported");
	if (scm("is_call_available", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE, 0,
	    0, &answer) != 0 || answer != 1) {
		return false;
	}
	scm("pas_init_image", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_PAS_INIT_IMAGE, 0, 0, &answer);
	scm("pas_auth_and_reset", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_PAS_AUTH_AND_RESET, 0, 0, &answer);
	scm("gpu_init_regs?", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_GPU_INIT_REGS, 0, 0, &answer);
	scm("pas_is_supported(13)", (how & ~SCM_FAST) | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer);
	return true;
}

/* ---- step 12: zap shader signature (gen80000_zap.mbn) ------------------------------------------------- */

static const uint8_t *
image_file(const char *directory, const char *name, uint64_t *size)
{
	int disk = -1;
	const uint8_t *data = hakios_image_file(directory, name, size, &disk);

	if (data != NULL) {
		printf("adreno: %u: %s/%s: %llu bytes (/dev/md%d)\n", step, directory, name, *size, disk);
		return data;
	}
	printf("adreno: %u: missing %s/%s in small image\n", step, directory, name);
	return NULL;
}

static bool
zap_mdt_and_load(uint64_t *hdr_phys, const uint8_t **load_ptr, uint64_t *load_size)
{
	const uint8_t *mbn;
	vm_offset_t page = 0;
	uint64_t size = 0;
	uint32_t phoff, phnum;
	uint32_t hdr_sz, load_off, load_sz, hash_off, hash_sz;

	mbn = image_file("fw", "gen80000_zap.mbn", &size);
	if (mbn == NULL || size < 52) {
		return false;
	}
	if (memcmp(mbn, "\177ELF\1", 5) != 0) {
		printf("adreno: %u: gen80000_zap.mbn is not ELF32\n", step);
		return false;
	}
	memcpy(&phoff, mbn + 28, 4);
	phnum = mbn[44] | (mbn[45] << 8);
	if (phnum < 3 || phoff + phnum * 32 > size) {
		printf("adreno: %u: unexpected phnum %u\n", step, phnum);
		return false;
	}
	hdr_sz = phoff + phnum * 32;
	memcpy(&load_off, mbn + phoff + 32 + 4, 4);
	memcpy(&load_sz, mbn + phoff + 32 + 16, 4);
	memcpy(&hash_off, mbn + phoff + 64 + 4, 4);
	memcpy(&hash_sz, mbn + phoff + 64 + 16, 4);
	printf("adreno: %u: zap ELF phnum=%u hdr=%#x load=(%#x,%#x) hash=(%#x,%#x)\n", step, phnum, hdr_sz, load_off,
	    load_sz, hash_off, hash_sz);
	if (hdr_sz + hash_sz > PAGE_SIZE || (uint64_t)load_off + load_sz > size || (uint64_t)hash_off + hash_sz > size) {
		return false;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)page, mbn, hdr_sz);
	memcpy((void *)(page + hdr_sz), mbn + hash_off, hash_sz);
	to_memory(page, PAGE_SIZE);
	*hdr_phys = kvtophys(page);
	if (load_ptr != NULL) {
		*load_ptr = mbn + load_off;
	}
	if (load_size != NULL) {
		*load_size = load_sz;
	}
	return true;
}

static bool
step_zap_signature(void)
{
	uint64_t header = 0, answer = ~0ull;
	int32_t result;

	announce("build zap MDT from fw/gen80000_zap.mbn and hand to TrustZone (PAS 13)");
	if (!zap_mdt_and_load(&header, NULL, NULL)) {
		return false;
	}
	result = scm("pas_init_image(zap)", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer);
	if (result == 0 && answer == 0) {
		printf("adreno: %u: TRUSTZONE ACCEPTS ZAP SIGNATURE\n", step);
		return true;
	}
	printf("adreno: %u: TrustZone rejected zap signature: ret=%d ans=%#llx\n", step, result, answer);
	return false;
}

/* ---- step 13 & 14: GMU space and firmware (gen80600_gmu.bin) ----------------------------------------- */

#define GMU_ITCM_ADDRESS        0x00000000u
#define GMU_DTCM_ADDRESS        0x10004000u
#define GMU_TCM_SIZE            0x4000u
#define GMU_LOG_ADDRESS         0x60002000u
#define GMU_LOG_SIZE            0x4000u
#define GMU_HFI_ADDRESS         0x60006000u
#define GMU_STREAM              5
#define GMU_MATCH               1

struct gmu_firmware_block {
	uint32_t address, size, type, value;
};
#define GMU_FIRMWARE_NEEDS      1
#define GMU_FIRMWARE_NEEDS_KEPT 7

static struct gpu_space gmu_space = { .name = "the GMU", .context = 1 };
static struct gpu_block gmu_blocks[16], gmu_log, gmu_hfi, gmu_debug;
static unsigned gmu_block_count;
static const uint8_t *gmu_firmware;
static uint64_t gmu_firmware_size;
static bool gmu_space_is_on, gmu_runs, gmu_talks, core_is_on, rsc_awake, cx_off;

static bool
in_tcm(uint32_t address)
{
	return address - GMU_ITCM_ADDRESS < GMU_TCM_SIZE || address - GMU_DTCM_ADDRESS < GMU_TCM_SIZE;
}

static bool
step_gmu_space(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("parse fw/gen80600_gmu.bin and map SMMU context 1 for the GMU");
	gmu_firmware = image_file("fw", "gen80600_gmu.bin", &gmu_firmware_size);
	if (gmu_firmware == NULL) {
		return false;
	}
	for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
		struct gmu_firmware_block block;

		memcpy(&block, gmu_firmware + at, sizeof(block));
		at += sizeof(block) + block.size;
		if (at > gmu_firmware_size) {
			return false;
		}
		if (block.size != 0 || (block.type != GMU_FIRMWARE_NEEDS && block.type != GMU_FIRMWARE_NEEDS_KEPT) ||
		    in_tcm(block.address)) {
			continue;
		}
		if (gmu_block_count == sizeof(gmu_blocks) / sizeof(gmu_blocks[0]) || (block.address & 4095) ||
		    block.value > 0x100000 ||
		    !block_new(&gmu_space, &gmu_blocks[gmu_block_count++], block.address, block.value, PTE_GMU)) {
			printf("adreno: %u: cannot alloc %#x at %#x\n", step, block.value, block.address);
			return false;
		}
	}
	if (!block_new(&gmu_space, &gmu_log, GMU_LOG_ADDRESS, GMU_LOG_SIZE, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_hfi, GMU_HFI_ADDRESS, 4 * 4096u, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_debug, 0x60400000u, 7 * 4096u, PTE_GMU)) {
		return false;
	}
	if (!smmu_layout()) {
		return false;
	}
	gmu_space_is_on = true;
	return space_on(&gmu_space, GMU_MATCH, GMU_STREAM);
}

static bool
step_gmu_firmware(void)
{
	uint32_t wrong = 0;

	if (!cx_ready() || gmu_firmware == NULL) {
		return false;
	}
	announce("load gen80600_gmu.bin into ITCM/DTCM and GMU SMMU blocks");
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	for (int pass = 0; pass < 2; pass++) {
		for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
			struct gmu_firmware_block block;
			const uint8_t *data = gmu_firmware + at + sizeof(block);

			memcpy(&block, gmu_firmware + at, sizeof(block));
			at += sizeof(block) + block.size;
			if (block.size == 0) {
				continue;
			}
			if (in_tcm(block.address) && (uint64_t)block.address + block.size <= 0x100000000ull &&
			    in_tcm(block.address + block.size - 1)) {
				uint32_t registers = block.address < GMU_DTCM_ADDRESS ?
				    GMU_ITCM + block.address - GMU_ITCM_ADDRESS :
				    GMU_DTCM + block.address - GMU_DTCM_ADDRESS;

				for (uint32_t offset = 0; offset + 4 <= block.size; offset += 4) {
					uint32_t word;

					memcpy(&word, data + offset, sizeof(word));
					if (pass == 0) {
						wr(gmu.base + registers + offset, word);
					} else if (rd(gmu.base + registers + offset) != word) {
						wrong++;
					}
				}
				if (pass == 1) {
					printf("adreno: %u: %#x bytes to TCM %#x\n", step, block.size, block.address);
				}
				continue;
			}
			for (unsigned i = 0; pass == 0 && i <= gmu_block_count; i++) {
				if (i == gmu_block_count) {
					printf("adreno: %u: no block for %#x (%#x bytes)\n", step, block.address, block.size);
					return false;
				}
				if (block.address >= gmu_blocks[i].address &&
				    (uint64_t)block.address + block.size <= gmu_blocks[i].address + gmu_blocks[i].size) {
					memcpy((void *)(gmu_blocks[i].memory + (block.address - gmu_blocks[i].address)),
					    data, block.size);
					to_memory(gmu_blocks[i].memory, gmu_blocks[i].size);
					printf("adreno: %u: %#x bytes to GMU mem %#x\n", step, block.size, block.address);
					break;
				}
			}
		}
	}
	if (wrong) {
		printf("adreno: %u: %u TCM words mismatch\n", step, wrong);
		return false;
	}
	printf("adreno: %u: GMU FW LOADED: core %#x, power %#x, HFI %#x\n", step,
	    rd(gmu.base + GMU_DTCM_VERSIONS), rd(gmu.base + GMU_DTCM_VERSIONS + 8),
	    rd(gmu.base + GMU_DTCM_VERSIONS + 16));
	return true;
}

/* ---- step 15 & 16: start GMU and HFI queues (A8XX) --------------------------------------------------- */

struct hfi_queue {
	uint32_t status, start, type, words, message_words, unused[5], read, write;
};
struct hfi_table {
	uint32_t version, words, first_queue, queue_words, queues, active_queues;
	struct hfi_queue queue[17];
};
#define HFI_QUEUES              3
#define HFI_QUEUE_WORDS         1024
#define HFI_QUEUE_AT(n)         (4096u + 4096u * (n))
#define GMU_STARTED_MASK        0x1ff
#define GMU_STARTED             0x100
#define GMU_FAILED              0xe00

static volatile struct hfi_table *hfi;

static bool
step_gmu_start(void)
{
	static const uint8_t priority[HFI_QUEUES] = { 10, 10, 10 };
	uint32_t result = 0, gmu_chipid = 0x08060000;

	if (!cx_ready() || !gmu_space_is_on) {
		return false;
	}
	PE_parse_boot_argn("adreno_gmu_chipid", &gmu_chipid, sizeof(gmu_chipid));
	hfi = (volatile struct hfi_table *)block_uncached(&gmu_hfi);
	if (hfi == NULL) {
		printf("adreno: %u: HFI pages are not contiguous\n", step);
		return false;
	}
	hfi->words = sizeof(struct hfi_table) / 4;
	hfi->first_queue = 6;
	hfi->queue_words = sizeof(struct hfi_queue) / 4;
	hfi->queues = hfi->active_queues = HFI_QUEUES;
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].start = GMU_HFI_ADDRESS + HFI_QUEUE_AT(i);
		hfi->queue[i].type = i | (uint32_t)priority[i] << 8;
		hfi->queue[i].words = HFI_QUEUE_WORDS;
		hfi->queue[i].status = 1;
	}

	announce("configure A8XX GMU registers and release CM3 reset");
	uint64_t tz_ans = 0;
	scm("gpu_init_regs(ALWAYS|TSENSE)", SCM_64 | SCM_SIP | SCM_GPU_INIT_REGS, SCM_ONE_VALUE, 0x9, 0, 0, &tz_ans);
	get(&cx_misc, "sw_fuse_value", CX_MISC_SW_FUSE_VALUE);
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		return false;
	}
	if (rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 2);
		wait_for(&gmu, GMU_RSCC_CONTROL_ACK, 2, 2, 100);
		wait_for(&rscc, RSCC_SEQ_BUSY_DRV0, ~0u, 0, 100);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	rsc_awake = true;
	put(&gmu, "cx_falnext_intf", A8XX_GMU_CX_FALNEXT_INTF, 1);
	put(&gmu, "cx_fal_intf", A8XX_GMU_CX_FAL_INTF, 1);
	put(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT, 0);
	put(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG, 2);
	put(&gmu, "hfi_qtbl_addr", GMU_HFI_QTBL_ADDR, GMU_HFI_ADDRESS);
	put(&gmu, "hfi_qtbl_info", GMU_HFI_QTBL_INFO, 1);
	put(&gmu, "ahb_fence_range_0", GMU_AHB_FENCE_RANGE_0, (1u << 31) | (0x32u << 18) | 0x8c0u);
	put(&gmu, "cm3_cfg", GMU_CM3_CFG, 0x4052);
	put(&gmu, "general_10 (chipid)", A8XX_GMU_GENERAL_10, gmu_chipid);
	put(&gmu, "general_8 (log)", A8XX_GMU_GENERAL_8, GMU_LOG_ADDRESS | (GMU_LOG_SIZE / 4096 - 1));
	put(&gmu, "general_9 (log wptr)", A8XX_GMU_GENERAL_9, 0);
	put(&gbif, "qsb_side0", GBIF_QSB_SIDE0, 0x00071e20);
	put(&gbif, "qsb_side1", GBIF_QSB_SIDE1, 0x00071e20);
	put(&gbif, "qsb_side2", GBIF_QSB_SIDE2, 0x00071e20);
	put(&gbif, "qsb_side3", GBIF_QSB_SIDE3, 0x00071e20);
	put(&gbif, "cx_config", GBIF_CX_CONFIG, 0x20023000);
	put(&gmu, "mrc_gbif_qos_ctrl", GMU_MRC_GBIF_QOS_CTRL, 0x33);
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gmu, "sys_bus_config", GMU_SYS_BUS_CONFIG, 1);
	put(&gmu, "icache_config", GMU_ICACHE_CONFIG, 1);
	put(&gmu, "dcache_config", GMU_DCACHE_CONFIG, 1);
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, 0xffffffff);


	gmu_runs = true;
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 0);
	for (int i = 0; i < 5000 && (result & GMU_STARTED_MASK) != GMU_STARTED && !(result & GMU_FAILED); i++) {
		sleep_us(100);
		result = rd(gmu.base + GMU_CM3_FW_INIT_RESULT);
	}
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	if (space_faulted(&gmu_space) || (result & GMU_STARTED_MASK) != GMU_STARTED) {
		get(&gmu, "cm3_sysreset_now", GMU_CM3_SYSRESET);
		get(&gmu, "cm3_boot_cfg_now", GMU_CM3_BOOT_CONFIG);
		get(&gmu, "cm3_cfg_now", GMU_CM3_CFG);
		get(&gmu, "sys_bus_cfg_now", GMU_SYS_BUS_CONFIG);
		get(&gmu, "pwr_clk_status_now", A8XX_GMU_PWR_CLK_STATUS);
		get(&gmu, "ao_cx_busy_now", GMU_AO_GPU_CX_BUSY_STATUS);
		get(&gmu, "dtcm 7fdc", GMU_DTCM_VERSIONS - 4);
		for (uint32_t i = 0; i < 5; i++) {
			get(&gmu, "dtcm trace", GMU_DTCM_VERSIONS + 4 * i);
		}
		get(&smmu, "sgfsr", SMMU_SGFSR);
		get(&smmu, "cb1 fsr", smmu_context(&gmu_space) + SMMU_CB_FSR);
		get(&smmu, "cb1 far_lo", smmu_context(&gmu_space) + SMMU_CB_FAR);
		get(&smmu, "cb1 fsynr0", smmu_context(&gmu_space) + SMMU_CB_FSYNR0);
		get(&gmu, "icache_cfg", GMU_ICACHE_CONFIG);
		get(&gmu, "dcache_cfg", GMU_DCACHE_CONFIG);
		get(&gmu, "dcache_status", GMU_WORD(0x1f409));
		get(&gmu, "icache_status", GMU_WORD(0x1f40a));
		to_memory(gmu_log.memory, 256);
		volatile const uint32_t *lg = (volatile const uint32_t *)gmu_log.memory;
		printf("adreno: %u: gmu_log[0..7]: %#x %#x %#x %#x %#x %#x %#x %#x\n", step,
		    lg[0], lg[1], lg[2], lg[3], lg[4], lg[5], lg[6], lg[7]);
		printf("adreno: %u: GMU FW did not come up (%#x)\n", step, result);
		return false;
	}
	printf("adreno: %u: THE GMU FIRMWARE RUNS\n", step);
	return true;
}

static bool
step_gmu_queues(void)
{
	if (!cx_ready() || !gmu_runs) {
		return false;
	}
	announce("start GMU HFI queues (A8XX AOP configures PDC/RSCC)");
	put(&gmu, "hfi_ctrl_init", GMU_HFI_CTRL_INIT, 1);
	if (!wait_for(&gmu, GMU_HFI_CTRL_STATUS, 1, 1, 500)) {
		get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
		get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
		space_faulted(&gmu_space);
		return false;
	}
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	gmu_talks = true;
	printf("adreno: %u: THE GMU HFI QUEUES ARE UP\n", step);
	return !space_faulted(&gmu_space);
}

/* ---- step 17: A8XX HFI tables and 3D core power ----------------------------------------------------- */

#define HFI_BW_TABLE            3
#define HFI_CORE_FW_START       14
#define HFI_TABLE               15
#define HFI_TABLE_GPU_PERF      1
#define HFI_START               10
#define HFI_GX_BW_PERF_VOTE     30
#define HFI_PREPARE_SLUMBER     33
#define HFI_ERROR               100
#define HFI_ANSWER              1
#define HFI_NO_INDEX            0xff

struct hfi_bw_table {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};

static uint32_t hfi_number;

static bool
hfi_receive(unsigned which, uint32_t number, uint32_t *verdict)
{
	volatile struct hfi_queue *queue = &hfi->queue[which];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(which));
	bool answered = false;

	while (queue->read != queue->write) {
		uint32_t message[8] = { 0 }, at = queue->read % HFI_QUEUE_WORDS, words = data[at] >> 8 & 0xff;

		for (uint32_t i = 0; i < words; i++) {
			if (i < 8) {
				message[i] = data[at];
			}
			at = (at + 1) % HFI_QUEUE_WORDS;
		}
		queue->read = (at + 3) / 4 * 4 % HFI_QUEUE_WORDS;
		if ((message[0] >> 16 & 0xf) == HFI_ANSWER && message[1] >> 20 == number) {
			*verdict = message[2];
			answered = true;
		} else if ((message[0] & 0xff) == HFI_ERROR) {
			message[7] = 0;
			printf("adreno: %u: GMU ERROR: %u, %u, \"%s\"\n", step, message[1] >> 16,
			    message[1] & 0xffff, (const char *)&message[2]);
		} else {
			printf("adreno: %u: GMU msg q%u (%u w): %#x %#x %#x\n", step, which, words,
			    message[0], message[1], message[2]);
		}
		if (words == 0) {
			break;
		}
	}
	return answered;
}

static bool
hfi_send(const char *what, uint32_t id, uint32_t *message, uint32_t words)
{
	volatile struct hfi_queue *queue = &hfi->queue[0];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(0));
	uint32_t at = queue->write % HFI_QUEUE_WORDS, number = ++hfi_number & 0xfff, verdict = 0, waiting = 0;
	bool answered = false;

	message[0] = id | words << 8 | number << 20;
	printf("adreno: %u: HFI send %s: id=%u words=%u seq=%u\n", step, what, id, words, number);
	hold(true);
	for (uint32_t i = 0; i < (words + 3) / 4 * 4; i++) {
		data[at] = i < words ? message[i] : 0xfafafafa;
		at = (at + 1) % HFI_QUEUE_WORDS;
	}
	queue->write = at;
	settle();
	wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1);
	for (int i = 0; i < 10000 && !answered; i++) {
		sleep_us(100);
		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		if (waiting & 1) {
			wr(gmu.base + GMU_GMU2HOST_INTR_CLR, 1);
			answered = hfi_receive(1, number, &verdict);
		}
		if (rd(gmu.base + GMU_CM3_FW_INIT_RESULT) & GMU_FAILED) {
			break;
		}
	}
	hfi_receive(2, ~0u, &waiting);
	if (!answered || verdict != 0) {
		printf("adreno: %u: GMU %s (%#x) on %s; fw_init=%#x\n", step,
		    answered ? "rejected" : "timeout", verdict, what, rd(gmu.base + GMU_CM3_FW_INIT_RESULT));
		space_faulted(&gmu_space);
		return false;
	}
	printf("adreno: %u: GMU accepted %s\n", step, what);
	return true;
}

static bool
rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *sec, unsigned sec_levels,
    uint32_t *vote)
{
	unsigned at, with = 0;

	for (at = 0; at < rail_levels && rail[at] < level; at++) {
	}
	if (at == rail_levels || sec_levels == 0) {
		return false;
	}
	while (with + 1 < sec_levels && sec[with] < rail[at]) {
		with++;
	}
	*vote = (uint32_t)rail[at] << 16 | with << 8 | at;
	return true;
}

static struct block gpu = { "gpu", 0x03d00000, 0x40000 };
#define GPU_WORD(n)                     (4u * (n))
#define A8XX_RBBM_GBIF_HALT             GPU_WORD(0x000a)
#define A8XX_RBBM_GBIF_HALT_ACK         GPU_WORD(0x000b)
#define A8XX_RBBM_STATUS                GPU_WORD(0x0012)
#define A8XX_RBBM_INTERFACE_HANG_CNTL   GPU_WORD(0x002f)
#define A8XX_RBBM_INT_CLEAR_CMD         GPU_WORD(0x0061)
#define A8XX_RBBM_INT_0_MASK            GPU_WORD(0x0062)
#define A8XX_RBBM_INT_0_STATUS          GPU_WORD(0x006a)
#define A8XX_RBBM_PERFCTR_GPU_BUSY_MASK GPU_WORD(0x019e)
#define A8XX_RBBM_PERFCTR_CNTL          GPU_WORD(0x0460)
#define A8XX_CP_RB_BASE                 GPU_WORD(0x0800)
#define A8XX_CP_RB_CNTL                 GPU_WORD(0x0802)
#define A8XX_CP_RB_RPTR                 GPU_WORD(0x0806)
#define A8XX_CP_RB_WPTR                 GPU_WORD(0x0807)
#define A8XX_CP_SQE_CNTL                GPU_WORD(0x0815)
#define A8XX_CP_SQE_INSTR_BASE          GPU_WORD(0x0816)
#define A8XX_CP_AQE_INSTR_BASE_0        GPU_WORD(0x0818)
#define A8XX_CP_APERTURE_CNTL_HOST      GPU_WORD(0x081c)
#define A8XX_CP_APRIV_CNTL_PIPE         GPU_WORD(0x084d)
#define A8XX_CP_PROTECT_CNTL_PIPE       GPU_WORD(0x084e)
#define A8XX_CP_PROTECT_STATUS_PIPE     GPU_WORD(0x084f)
#define A8XX_RBBM_GBIF_CLIENT_QOS_CNTL  GPU_WORD(0x0008)
#define A8XX_RBBM_WAIT_IDLE_CLOCKS      GPU_WORD(0x0010)
#define A8XX_RBBM_WAIT_IDLE_CLOCKS2     GPU_WORD(0x0011)
#define A8XX_RBBM_CGC_P2S_CNTL          GPU_WORD(0x009d)
#define A8XX_RBBM_NC_MODE_CNTL          GPU_WORD(0x0440)
#define A8XX_RBBM_SLICE_PERFCTR_CNTL    GPU_WORD(0x0500)
#define A8XX_RBBM_SLICE_HANG_INT_CNTL   GPU_WORD(0x058f)
#define A8XX_RBBM_SLICE_NC_MODE_CNTL    GPU_WORD(0x05ec)
#define A8XX_CP_HW_FAULT_STATUS_PIPE    GPU_WORD(0x08b3)
#define A8XX_CP_HW_FAULT_MASK_PIPE      GPU_WORD(0x08b4)
#define A8XX_CP_INTERRUPT_STATUS_GLOBAL GPU_WORD(0x08b5)
#define A8XX_CP_INTERRUPT_MASK_GLOBAL   GPU_WORD(0x08b6)
#define A8XX_CP_INTERRUPT_STATUS_PIPE   GPU_WORD(0x08b7)
#define A8XX_CP_INTERRUPT_MASK_PIPE     GPU_WORD(0x08b8)
#define A8XX_VSC_KMD_DBG_ECO_CNTL       GPU_WORD(0x0df0)
#define A8XX_UCHE_MODE_CNTL             GPU_WORD(0x0e01)
#define A8XX_UCHE_CACHE_WAYS            GPU_WORD(0x0e04)
#define A8XX_UCHE_WRITE_THRU_BASE       GPU_WORD(0x0e06)
#define A8XX_UCHE_TRAP_BASE             GPU_WORD(0x0e08)
#define A8XX_UCHE_VARB_IDLE_TIMEOUT     GPU_WORD(0x0e10)
#define A8XX_UCHE_CLIENT_PF             GPU_WORD(0x0e11)
#define A8XX_UCHE_GBIF_GX_CONFIG        GPU_WORD(0x0e12)
#define A8XX_UCHE_HW_DBG_CNTL           GPU_WORD(0x0e16)
#define A8XX_UCHE_CCHE_MODE_CNTL        GPU_WORD(0x0f01)
#define A8XX_UCHE_CCHE_CACHE_WAYS       GPU_WORD(0x0f02)
#define A8XX_UCHE_CCHE_WRITE_THRU_BASE  GPU_WORD(0x0f04)
#define A8XX_UCHE_CCHE_TRAP_BASE        GPU_WORD(0x0f06)
#define A8XX_UCHE_CCHE_GC_GMEM_MIN      GPU_WORD(0x0f08)
#define A8XX_GRAS_NC_MODE_CNTL          GPU_WORD(0x8700)
#define A8XX_GRAS_DBG_ECO_CNTL          GPU_WORD(0x8702)
#define A8XX_RB_CCU_DBG_ECO_CNTL        GPU_WORD(0x8e06)
#define A8XX_RB_CCU_CNTL                GPU_WORD(0x8e07)
#define A8XX_RB_CCU_NC_MODE_CNTL        GPU_WORD(0x8e08)
#define A8XX_RB_GC_GMEM_PROTECT         GPU_WORD(0x8e09)
#define A8XX_RB_CTX_GMEM_SAVE_RESTORE   GPU_WORD(0x8e50)
#define A8XX_RB_CMP_NC_MODE_CNTL        GPU_WORD(0x8f00)
#define A8XX_RB_RESOLVE_PREFETCH_CNTL   GPU_WORD(0x8f01)
#define A8XX_RB_CMP_DBG_ECO_CNTL        GPU_WORD(0x8f02)
#define A8XX_VPC_FLATSHADE_MODE_CNTL    GPU_WORD(0x9741)
#define A8XX_PC_AUTO_VERTEX_STRIDE      GPU_WORD(0x9e0a)
#define A8XX_PC_VIS_STREAM_CNTL         GPU_WORD(0x9e0d)
#define A8XX_PC_CHICKEN_BITS_3          GPU_WORD(0x9e22)
#define A8XX_PC_CHICKEN_BITS_4          GPU_WORD(0x9e23)
#define A8XX_PC_CHICKEN_BITS_1          GPU_WORD(0x9e50)
#define A8XX_PC_CTX_STABILIZE_CNTL_1    GPU_WORD(0x9e64)
#define A8XX_PC_CHICKEN_BITS_2          GPU_WORD(0x9f20)
#define A8XX_VFD_DBG_ECO_CNTL           GPU_WORD(0xa600)
#define A8XX_VFD_CB_BV_THRESHOLD        GPU_WORD(0xa639)
#define A8XX_VFD_CB_BR_THRESHOLD        GPU_WORD(0xa63a)
#define A8XX_VFD_CB_BUSY_REQ_CNT        GPU_WORD(0xa63b)
#define A8XX_VFD_CB_LP_REQ_CNT          GPU_WORD(0xa63c)
#define A8XX_SP_NC_MODE_CNTL            GPU_WORD(0xae02)
#define A8XX_SP_CHICKEN_BITS_1          GPU_WORD(0xae08)
#define A8XX_SP_CHICKEN_BITS_2          GPU_WORD(0xae09)
#define A8XX_SP_CHICKEN_BITS_3          GPU_WORD(0xae0a)
#define A8XX_SP_PERFCTR_SHADER_MASK     GPU_WORD(0xae0f)
#define A8XX_SP_HLSQ_GC_GMEM_MIN        GPU_WORD(0xae10)
#define A8XX_SP_HLSQ_TIMEOUT_DP         GPU_WORD(0xae6b)
#define A8XX_TPL1_DBG_ECO_CNTL          GPU_WORD(0xb600)
#define A8XX_TPL1_DBG_ECO_CNTL1         GPU_WORD(0xb602)
#define A8XX_TPL1_NC_MODE_CNTL          GPU_WORD(0xb604)
#define PIPE_NONE                       0u
#define PIPE_BR                         1u
#define PIPE_BV                         2u
#define PIPE_AQE0                       4u
#define PIPE_AQE1                       5u
#define PIPE_DDE_BR                     6u
#define PIPE_DDE_BV                     7u
#define A8XX_RBBM_SECVID_TRUST_CNTL     GPU_WORD(0xf400)
#define A8XX_RBBM_SECVID_TSB_BASE       GPU_WORD(0xf800)
#define A8XX_RBBM_SECVID_TSB_SIZE       GPU_WORD(0xf802)
#define A8XX_RBBM_SECVID_TSB_CNTL       GPU_WORD(0xf803)

#define GMU_CORE_REQUEST                (1u << 30)
#define GMU_CORE_GRANTED                (1u << 31)

static uint32_t core_khz;

/* Runtime GPU DVFS & idle OPP scaling (P0-1: Thermal DVFS + Idle Power Scaling). */
static const uint32_t gmu_opp_khz[] = {
	0, 264000, 362000, 510000, 644000, 688000, 763000, 873000, 937000, 1050000, 1100000, 1150000
};
#define GMU_OPP_MAX 11u
static LCK_GRP_DECLARE(gmu_dvfs_grp, "hakios-gmu-dvfs");
static LCK_MTX_DECLARE(gmu_dvfs_lock, &gmu_dvfs_grp);
static uint32_t gmu_target_opp = 5;
static uint32_t gmu_thermal_cap_opp = GMU_OPP_MAX;
static uint32_t gmu_cur_opp = 5;
static uint32_t gmu_idle_opp = 1;       /* 264 MHz when idle > gpu_idle_ms (0 = disabled) */
static volatile uint64_t gmu_boost_until = 0;
static uint32_t gmu_idle_ms = 200;
static volatile bool gmu_in_idle = false;
static volatile uint64_t gmu_last_submit_at = 0;
static volatile bool gmu_idle_armed = false;
static thread_call_t gmu_idle_call = NULL;
static uint64_t gmu_idle_entries = 0;

/* Load + frame-budget dynamic GPU governor (ported from ios-hyper adreno_gen8.c gov_thread).
 * Keeps GPU cool on light UI frames (644-873 MHz) and instantly boosts to OPP 11 (1150 MHz)
 * whenever load >= 85% or a single submission exceeds gpu_frame_us (4500 us for 120 Hz) or on touch.
 * Preserves SM8735 0-hang invariant: HFI OPP votes are only sent when GX ring is idle. */
static uint32_t gmu_gov_look_ms = 16u;  /* ios-hyper a05035a: 16 ms (2 frames at 120 Hz) */
#define GOV_LOOK_MS             (gmu_gov_look_ms >= 4u && gmu_gov_look_ms <= 200u ? gmu_gov_look_ms : 16u)
#define GOV_LOAD                55u
#define GOV_JUMP                85u
#define GOV_DOWN_LOOKS          ((200u + GOV_LOOK_MS - 1u) / GOV_LOOK_MS)
#define GOV_LEAST               3u      /* 510 MHz active floor (cooler light frames) */
static uint32_t gmu_gov_wake_opp = 10u; /* P0-9: 1100 MHz wake from idle for instant 120 Hz animation start */
#define GOV_WAKE                (gmu_gov_wake_opp <= GMU_OPP_MAX ? gmu_gov_wake_opp : 10u)
#define GOV_SAY_MS              30000u

static uint32_t gmu_gov_on = 1;
static uint32_t gmu_gov_frame_us = 4000;
static volatile uint32_t gmu_gov_opp = GMU_OPP_MAX;
static volatile uint64_t gmu_gov_busy_ticks = 0;
static volatile uint64_t gmu_gov_longest_ticks = 0;
static volatile uint32_t gmu_gov_submits = 0;
static bool gmu_gov_started = false;

static bool
hfi_send_quiet(uint32_t id, uint32_t *message, uint32_t words)
{
	volatile struct hfi_queue *queue = &hfi->queue[0];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(0));
	uint32_t at = queue->write % HFI_QUEUE_WORDS, number = ++hfi_number & 0xfff, verdict = 0, waiting = 0;
	bool answered = false;

	message[0] = id | words << 8 | number << 20;
	for (uint32_t i = 0; i < (words + 3) / 4 * 4; i++) {
		data[at] = i < words ? message[i] : 0xfafafafa;
		at = (at + 1) % HFI_QUEUE_WORDS;
	}
	queue->write = at;
	settle();
	wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1);
	for (int i = 0; i < 2000 && !answered; i++) {
		sleep_us(10);
		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		if (waiting & 1) {
			wr(gmu.base + GMU_GMU2HOST_INTR_CLR, 1);
			answered = hfi_receive(1, number, &verdict);
		}
		if (rd(gmu.base + GMU_CM3_FW_INIT_RESULT) & GMU_FAILED) {
			break;
		}
	}
	hfi_receive(2, ~0u, &waiting);
	return answered && verdict == 0;
}

static void
gmu_vote_opp_locked(uint32_t opp)
{
	if (opp < 1) opp = 1;
	if (opp > GMU_OPP_MAX) opp = GMU_OPP_MAX;
	if (opp == gmu_cur_opp || !gmu_talks || !core_is_on) {
		return;
	}
	uint32_t vote[4] = { 0, 1, opp, 1 };
	if (hfi_send_quiet(HFI_GX_BW_PERF_VOTE, vote, 4)) {
		gmu_cur_opp = opp;
		core_khz = gmu_opp_khz[opp];
	}
}

static uint32_t
gmu_active_opp(void)
{
	uint32_t target = gmu_target_opp;
	uint32_t cap = __atomic_load_n(&gmu_thermal_cap_opp, __ATOMIC_ACQUIRE);
	uint32_t top = target < cap ? target : cap;
	if (gmu_gov_on) {
		uint32_t gov = __atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE);
		if (gov < 1u) gov = 1u;
		if (gov < top) {
			return gov;
		}
	}
	return top;
}

extern bool hakios_gpu_done(uint32_t fence);
extern void hakios_cpufreq_touch_boost(void) __attribute__((weak));
extern uint32_t hakios_gpu_last(void);
static bool gmu_opp_dirty;
static uint64_t gmu_opp_dirty_since;

static void
gmu_idle_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	lck_mtx_lock(&gmu_dvfs_lock);
	gmu_idle_armed = false;
	if (!core_is_on || !gmu_talks || gmu_idle_opp == 0) {
		lck_mtx_unlock(&gmu_dvfs_lock);
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t last = __atomic_load_n(&gmu_last_submit_at, __ATOMIC_ACQUIRE);
	uint64_t idle_ticks = 0;
	nanoseconds_to_absolutetime((uint64_t)gmu_idle_ms * NSEC_PER_MSEC, &idle_ticks);
	uint64_t boost_until = __atomic_load_n(&gmu_boost_until, __ATOMIC_ACQUIRE);
	if (last != 0 && now >= last && (now - last) >= idle_ticks && now >= boost_until && hakios_gpu_done(hakios_gpu_last())) {
		uint32_t low = gmu_idle_opp < gmu_active_opp() ? gmu_idle_opp : gmu_active_opp();
		gmu_vote_opp_locked(low);
		__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
		__atomic_store_n(&gmu_in_idle, true, __ATOMIC_RELEASE);
		gmu_idle_entries++;
	} else if (gmu_idle_call != NULL) {
		uint64_t deadline;
		clock_interval_to_deadline(gmu_idle_ms, NSEC_PER_MSEC, &deadline);
		gmu_idle_armed = true;
		thread_call_enter_delayed(gmu_idle_call, deadline);
	}
	lck_mtx_unlock(&gmu_dvfs_lock);
}

static void
gmu_note_submit(void)
{
	uint64_t now = mach_absolute_time();
	__atomic_store_n(&gmu_last_submit_at, now, __ATOMIC_RELEASE);
	__atomic_add_fetch(&gmu_gov_submits, 1u, __ATOMIC_RELAXED);
	bool need_wake = __atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE);
	bool need_opp = __atomic_load_n(&gmu_opp_dirty, __ATOMIC_ACQUIRE);
	bool need_arm = (gmu_idle_opp != 0 && !__atomic_load_n(&gmu_idle_armed, __ATOMIC_RELAXED));
	if (need_wake || need_opp || need_arm) {
		lck_mtx_lock(&gmu_dvfs_lock);
		if (__atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
			gmu_vote_opp_locked(gmu_active_opp());
			__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
			__atomic_store_n(&gmu_in_idle, false, __ATOMIC_RELEASE);
			if (hakios_cpufreq_touch_boost != NULL) {
				hakios_cpufreq_touch_boost();
			}
		} else if (__atomic_load_n(&gmu_opp_dirty, __ATOMIC_ACQUIRE)) {
			/* Only send HFI OPP vote when GX ring is idle to avoid Adreno 825 mid-IB clock-switch hangs. */
			bool idle = hakios_gpu_done(hakios_gpu_last());
			if (!idle) {
				uint64_t force_ticks = 0;
				nanoseconds_to_absolutetime(500 * NSEC_PER_MSEC, &force_ticks);
				uint64_t since = __atomic_load_n(&gmu_opp_dirty_since, __ATOMIC_ACQUIRE);
				if (since != 0 && now >= since && (now - since) >= force_ticks) {
					for (unsigned w = 0; w < 300; w++) {
						if (hakios_gpu_done(hakios_gpu_last())) {
							idle = true;
							break;
						}
						delay_for_interval(50, NSEC_PER_USEC);
					}
				}
			}
			if (idle) {
				gmu_vote_opp_locked(gmu_active_opp());
				__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
			}
		}
		if (gmu_idle_opp != 0 && gmu_idle_call != NULL && !gmu_idle_armed) {
			uint64_t deadline;
			clock_interval_to_deadline(gmu_idle_ms, NSEC_PER_MSEC, &deadline);
			gmu_idle_armed = true;
			thread_call_enter_delayed(gmu_idle_call, deadline);
		}
		lck_mtx_unlock(&gmu_dvfs_lock);
	}
}

void
hakios_adreno_set_thermal_cap(uint32_t max_opp)
{
	if (max_opp < 1) max_opp = 1;
	if (max_opp > GMU_OPP_MAX) max_opp = GMU_OPP_MAX;
	__atomic_store_n(&gmu_thermal_cap_opp, max_opp, __ATOMIC_RELEASE);
	lck_mtx_lock(&gmu_dvfs_lock);
	if (core_is_on && gmu_talks && !__atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
		if (hakios_gpu_done(hakios_gpu_last())) {
			gmu_vote_opp_locked(gmu_active_opp());
			__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
		} else {
			/* Defer HFI OPP vote until GX is idle at the next submit/idle boundary. */
			__atomic_store_n(&gmu_opp_dirty_since, mach_absolute_time(), __ATOMIC_RELEASE);
			__atomic_store_n(&gmu_opp_dirty, true, __ATOMIC_RELEASE);
		}
	}
	lck_mtx_unlock(&gmu_dvfs_lock);
}

uint32_t
hakios_adreno_cur_opp(void)
{
	return gmu_cur_opp;
}

bool
hakios_adreno_is_idle(void)
{
	return __atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE);
}

void
hakios_adreno_touch_boost(void)
{
	uint64_t now = mach_absolute_time();
	uint64_t hold = 0;
	nanoseconds_to_absolutetime(400ULL * NSEC_PER_MSEC, &hold);
	__atomic_store_n(&gmu_boost_until, now + hold, __ATOMIC_RELEASE);
	if (gmu_gov_on) {
		uint32_t cap = __atomic_load_n(&gmu_thermal_cap_opp, __ATOMIC_ACQUIRE);
		uint32_t top = gmu_target_opp < cap ? gmu_target_opp : cap;
		if (__atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE) < top) {
			__atomic_store_n(&gmu_gov_opp, top, __ATOMIC_RELEASE);
			__atomic_store_n(&gmu_opp_dirty_since, now, __ATOMIC_RELEASE);
			__atomic_store_n(&gmu_opp_dirty, true, __ATOMIC_RELEASE);
		}
	}
	if (!__atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
		return;
	}
	lck_mtx_lock(&gmu_dvfs_lock);
	if (core_is_on && gmu_talks && __atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
		gmu_vote_opp_locked(gmu_active_opp());
		__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
		__atomic_store_n(&gmu_in_idle, false, __ATOMIC_RELEASE);
		if (gmu_idle_opp != 0 && gmu_idle_call != NULL && !gmu_idle_armed) {
			uint64_t deadline;
			clock_interval_to_deadline(400, NSEC_PER_MSEC, &deadline);
			gmu_idle_armed = true;
			thread_call_enter_delayed(gmu_idle_call, deadline);
		}
	}
	lck_mtx_unlock(&gmu_dvfs_lock);
}

static void
gmu_gov_apply(uint32_t want)
{
	uint32_t prev = __atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE);
	if (want == prev) {
		return;
	}
	__atomic_store_n(&gmu_gov_opp, want, __ATOMIC_RELEASE);
	lck_mtx_lock(&gmu_dvfs_lock);
	if (core_is_on && gmu_talks && !__atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
		uint32_t target = gmu_active_opp();
		if (target != gmu_cur_opp) {
			if (hakios_gpu_done(hakios_gpu_last())) {
				gmu_vote_opp_locked(target);
				__atomic_store_n(&gmu_opp_dirty, false, __ATOMIC_RELEASE);
			} else {
				/* Defer HFI OPP vote to next GX-idle submit/idle boundary (0-hang invariant). */
				__atomic_store_n(&gmu_opp_dirty_since, mach_absolute_time(), __ATOMIC_RELEASE);
				__atomic_store_n(&gmu_opp_dirty, true, __ATOMIC_RELEASE);
			}
		}
	}
	lck_mtx_unlock(&gmu_dvfs_lock);
}

static void
gmu_gov_thread(__unused void * param, __unused wait_result_t result)
{
	uint64_t then = mach_absolute_time(), said = then;
	uint64_t prev_busy = __atomic_load_n(&gmu_gov_busy_ticks, __ATOMIC_RELAXED);
	uint32_t prev_submits = __atomic_load_n(&gmu_gov_submits, __ATOMIC_RELAXED);
	uint32_t down = 0, down_most = 0, votes = 0, frame_raised = 0;
	uint64_t worked_us = 0;
	uint32_t ms_at[GMU_OPP_MAX + 1] = { 0 };

	for (;;) {
		delay_for_interval(GOV_LOOK_MS, NSEC_PER_MSEC);
		if (!core_is_on || !gmu_talks) {
			continue;
		}
		uint64_t now = mach_absolute_time(), ns = 0;
		absolutetime_to_nanoseconds(now - then, &ns);
		then = now;
		uint64_t us = ns / 1000u;
		uint32_t cur = gmu_cur_opp;
		if (cur <= GMU_OPP_MAX) {
			ms_at[cur] += (uint32_t)(us / 1000u);
		}
		uint64_t busy_now = __atomic_load_n(&gmu_gov_busy_ticks, __ATOMIC_RELAXED);
		uint64_t took_ticks = busy_now - prev_busy;
		prev_busy = busy_now;
		uint64_t took_us = took_ticks * 10u / 192u;
		worked_us += took_us;
		uint64_t longest_ticks = __atomic_exchange_n(&gmu_gov_longest_ticks, 0ULL, __ATOMIC_RELAXED);
		uint64_t longest_us = longest_ticks * 10u / 192u;
		uint32_t submits_now = __atomic_load_n(&gmu_gov_submits, __ATOMIC_RELAXED);
		uint32_t cap = __atomic_load_n(&gmu_thermal_cap_opp, __ATOMIC_ACQUIRE);
		uint32_t top = gmu_target_opp < cap ? gmu_target_opp : cap;
		uint32_t least = top < GOV_LEAST ? top : GOV_LEAST;
		uint32_t boost_until = (now < __atomic_load_n(&gmu_boost_until, __ATOMIC_ACQUIRE)) ? 1u : 0u;

		if (__atomic_load_n(&gmu_in_idle, __ATOMIC_ACQUIRE)) {
			/* While idle, pre-arm wake OPP so first submit wakes fast. */
			__atomic_store_n(&gmu_gov_opp, top < GOV_WAKE ? top : GOV_WAKE, __ATOMIC_RELEASE);
			down = down_most = 0;
		} else if (boost_until) {
			down = down_most = 0;
			if (__atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE) != top) {
				gmu_gov_apply(top);
				votes++;
			}
		} else if (submits_now == prev_submits && took_us == 0) {
			if (!hakios_gpu_done(hakios_gpu_last())) {
				down = down_most = 0;
				if (__atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE) != top) {
					gmu_gov_apply(top);
					votes++;
				}
			}
		} else {
			uint32_t cur_mhz = (cur >= 1u && cur <= GMU_OPP_MAX) ? (gmu_opp_khz[cur] / 1000u) : 644u;
			uint32_t load = (us != 0) ? (uint32_t)((took_us * 100u) / us) : 0u;
			if (load > 100u) load = 100u;
			uint32_t need = (uint32_t)(((uint64_t)cur_mhz * load) / GOV_LOAD);
			if (gmu_gov_frame_us != 0 && longest_us > gmu_gov_frame_us) {
				uint32_t fneed = (uint32_t)(((uint64_t)cur_mhz * longest_us) / gmu_gov_frame_us);
				if (fneed > need) {
					need = fneed;
					frame_raised++;
				}
			}
			uint32_t want = least;
			while (want < top && (gmu_opp_khz[want] / 1000u) < need) {
				want++;
			}
			if (load >= GOV_JUMP) {
				want = top;
			}
			uint32_t at = __atomic_load_n(&gmu_gov_opp, __ATOMIC_ACQUIRE);
			if (want >= at || at > top) {
				down = down_most = 0;
			} else {
				if (want > down_most) down_most = want;
				if (++down < GOV_DOWN_LOOKS) {
					want = at;
				} else {
					want = down_most;
					down = down_most = 0;
				}
			}
			if (want != at) {
				gmu_gov_apply(want);
				votes++;
			}
		}
		prev_submits = submits_now;
		absolutetime_to_nanoseconds(now - said, &ns);
		if (ns >= (uint64_t)GOV_SAY_MS * NSEC_PER_MSEC) {
			char line[160] = "";
			size_t n = 0;
			for (uint32_t i = 1u; i <= GMU_OPP_MAX && n + 16 < sizeof(line); i++) {
				if (ms_at[i] != 0) {
					n += (size_t)snprintf(line + n, sizeof(line) - n, " %u:%u", gmu_opp_khz[i] / 1000u, ms_at[i]);
				}
			}
			printf("adreno: gov: %llus worked %llums votes=%u frame_up=%u(%uus) cap=OPP%u MHz:ms%s\n",
			    ns / NSEC_PER_SEC, worked_us / 1000u, votes, frame_raised, gmu_gov_frame_us, cap, line);
			bzero(ms_at, sizeof(ms_at));
			worked_us = 0;
			votes = 0;
			frame_raised = 0;
			said = now;
		}
	}
}

static bool
step_core_power(void)
{
	/* All 11 active OPP levels from onyx-live.dts (speed-bin 0xf2 / 0x00) */
	static const struct {
		uint32_t khz, level;
	} speeds[] = {
		{ 0, 0 },
		{ 264000, 56 },   /* 1: 264 MHz */
		{ 362000, 64 },   /* 2: 362 MHz */
		{ 510000, 128 },  /* 3: 510 MHz */
		{ 644000, 192 },  /* 4: 644 MHz */
		{ 688000, 224 },  /* 5: 688 MHz */
		{ 763000, 256 },  /* 6: 763 MHz */
		{ 873000, 320 },  /* 7: 873 MHz */
		{ 937000, 384 },  /* 8: 937 MHz */
		{ 1050000, 400 }, /* 9: 1050 MHz */
		{ 1100000, 416 }, /* 10: 1100 MHz */
		{ 1150000, 432 }, /* 11: 1150 MHz */
	};
	static uint32_t perf_tbl[64];
	static struct hfi_bw_table bw;
	uint32_t core_start[2] = { 0, 0 }, start[1] = { 0 }, vote[4] = { 0, 1, 5, 1 };
	uint32_t granted = 0, speed = 0;
	uint16_t gfx[16], cx[16], mx[16], gmxc[16], gbx[16];
	unsigned gfx_levels = 0, cx_levels = 0, mx_levels = 0, gmxc_levels = 0, gbx_levels = 0;
	const uint16_t *sec;
	unsigned sec_levels;

	if (!cx_ready() || !gmu_talks) {
		return false;
	}
	if (!rpmh_resource("gfx.lvl", gfx, &gfx_levels) || !rpmh_resource("cx.lvl", cx, &cx_levels) ||
	    !rpmh_resource("mx.lvl", mx, &mx_levels)) {
		printf("adreno: %u: cmd_db missing gfx/cx/mx rails\n", step);
		return false;
	}
	rpmh_resource("gmxc.lvl", gmxc, &gmxc_levels);
	rpmh_resource("gbx.lvl", gbx, &gbx_levels);
	sec = gmxc_levels ? gmxc : mx;
	sec_levels = gmxc_levels ? gmxc_levels : mx_levels;

	uint32_t gpu_n = (uint32_t)(sizeof(speeds) / sizeof(speeds[0])), gmu_n = 2;
	uint32_t idx = 0;
	perf_tbl[idx++] = 0;    /* header */
	perf_tbl[idx++] = 0;    /* version */
	perf_tbl[idx++] = HFI_TABLE_GPU_PERF;
	perf_tbl[idx++] = gpu_n;
	perf_tbl[idx++] = 3;    /* gx stride */
	for (uint32_t i = 0; i < gpu_n; i++) {
		uint32_t gx_v = 0, dep_v = 0xffffffffu;
		if (!rail_vote(speeds[i].level, gfx, gfx_levels, sec, sec_levels, &gx_v)) {
			printf("adreno: %u: no gfx.lvl >= %u\n", step, speeds[i].level);
			return false;
		}
		if (i > 0) {
			unsigned mx_i = 0, bx_i = 0;
			while (mx_i + 1 < mx_levels && mx[mx_i] < speeds[i].level) {
				mx_i++;
			}
			dep_v = (0x3fffu << 14) | (mx_i << 8) | 0xffu;
			if (gbx_levels > 0) {
				uint16_t gx_lvl = (uint16_t)(gx_v >> 16);
				while (bx_i + 1 < gbx_levels && gbx[bx_i] < gx_lvl) {
					bx_i++;
				}
				dep_v = (dep_v & ~(0x3fu << 20)) | ((bx_i & 0x3fu) << 20);
			}
		}
		perf_tbl[idx++] = gx_v;
		perf_tbl[idx++] = dep_v;
		perf_tbl[idx++] = speeds[i].khz;
	}
	perf_tbl[idx++] = gmu_n;
	perf_tbl[idx++] = 2;    /* cx stride */
	uint32_t cx0 = 0, cx1 = 0;
	if (!rail_vote(0, cx, cx_levels, mx, mx_levels, &cx0) ||
	    !rail_vote(48, cx, cx_levels, mx, mx_levels, &cx1)) {
		return false;
	}
	perf_tbl[idx++] = cx0;
	perf_tbl[idx++] = 0;
	perf_tbl[idx++] = cx1;
	perf_tbl[idx++] = 200000;

	bw.levels = 2;
	bw.ddr_commands = 3;
	bw.ddr_wait = 7;
	bw.ddr_address[0] = rpmh_resource("SH0", NULL, NULL);
	bw.ddr_address[1] = rpmh_resource("MC0", NULL, NULL);
	bw.ddr_address[2] = rpmh_resource("ACV", NULL, NULL);
	bw.ddr_data[0][0] = bw.ddr_data[0][1] = bw.ddr_data[0][2] = 0x40000000;
	bw.ddr_data[1][0] = 0x6fffffff; /* SH0: commit|valid|max(16383,16383) */
	bw.ddr_data[1][1] = 0x6fffffff; /* MC0: commit|valid|max(16383,16383) */
	bw.ddr_data[1][2] = 0x60000008; /* ACV: commit|valid|active */
	bw.cnoc_commands = 1;
	bw.cnoc_wait = 1;
	bw.cnoc_address[0] = rpmh_resource("CN0", NULL, NULL);
	bw.cnoc_data[0][0] = 0x40000000;
	bw.cnoc_data[1][0] = 0x60000005; /* CN0 max level from cmd_db (levels: 8928 2 4 5) */
	if (!bw.ddr_address[0] || !bw.ddr_address[1] || !bw.ddr_address[2] || !bw.cnoc_address[0]) {
		return false;
	}
	if (PE_parse_boot_argn("adreno_speed", &speed, sizeof(speed)) && speed >= 1 && speed < gpu_n) {
		vote[2] = speed;
	}
	core_khz = speeds[vote[2]].khz;
	gmu_target_opp = vote[2];
	gmu_cur_opp = vote[2];
	{
		uint32_t v = 0;
		if (PE_parse_boot_argn("gpu_idle_opp", &v, sizeof(v))) {
			gmu_idle_opp = v <= GMU_OPP_MAX ? v : GMU_OPP_MAX;
		}
		if (PE_parse_boot_argn("gpu_idle_ms", &v, sizeof(v)) && v >= 10 && v <= 5000) {
			gmu_idle_ms = v;
		}
		if (PE_parse_boot_argn("gpu_gov", &v, sizeof(v))) {
			gmu_gov_on = v != 0 ? 1u : 0u;
		}
		if (PE_parse_boot_argn("gpu_frame_us", &v, sizeof(v)) && v <= 50000u) {
			gmu_gov_frame_us = v;
		}
		if (PE_parse_boot_argn("gpu_gov_look_ms", &v, sizeof(v)) && v >= 4u && v <= 200u) {
			gmu_gov_look_ms = v;
		}
		if (PE_parse_boot_argn("gpu_gov_wake_opp", &v, sizeof(v)) && v <= GMU_OPP_MAX) {
			gmu_gov_wake_opp = v;
		}
		gmu_gov_opp = vote[2];
		if (gmu_idle_call == NULL) {
			gmu_idle_call = thread_call_allocate(gmu_idle_tick, NULL);
		}
		if (gmu_gov_on && !gmu_gov_started) {
			thread_t gth = THREAD_NULL;
			if (kernel_thread_start(gmu_gov_thread, NULL, &gth) == KERN_SUCCESS) {
				gmu_gov_started = true;
				thread_deallocate(gth);
			}
		}
	}
	printf("adreno: %u: voting perf index %u (%u kHz, gfx.lvl %u, idle_opp=%u/%ums)\n",
	    step, vote[2], core_khz, speeds[vote[2]].level, gmu_idle_opp, gmu_idle_ms);

	announce("send A8XX HFI perf/bw tables and request 3D core power");
	if (!hfi_send("perf table", HFI_TABLE, perf_tbl, idx) ||
	    !hfi_send("bw table", HFI_BW_TABLE, &bw.header, sizeof(bw) / 4) ||
	    !hfi_send("core_fw_start", HFI_CORE_FW_START, core_start, 2) ||
	    !hfi_send("perf_vote", HFI_GX_BW_PERF_VOTE, vote, 4)) {
		return false;
	}

	put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
	for (int i = 0; i < 5000 && !(granted & GMU_CORE_GRANTED); i++) {
		sleep_us(100);
		granted = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
	}
	core_is_on = true;
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
	get(&gmu, "pwr_clk_status", A8XX_GMU_PWR_CLK_STATUS);
	get(&cx_misc, "gfx_pwr_clk_status", CX_MISC_GFX_PWR_CLK_STATUS);
	get(&gx_clkctl, "gx_clkctl_gdscr", GX_CLKCTL_GDSCR);
	if (!(granted & GMU_CORE_GRANTED)) {
		printf("adreno: %u: GMU did not grant 3D core power (%#x)\n", step, granted);
		return false;
	}
	if (!hfi_send("hfi_start", HFI_START, start, 1)) {
		return false;
	}
	announce("read 3D core A8XX RBBM registers (0x3d00000)");
	get(&gpu, "rbbm_status", A8XX_RBBM_STATUS);
	get(&gpu, "rbbm_int_0_status", A8XX_RBBM_INT_0_STATUS);
	get(&gpu, "cp_rb_base", A8XX_CP_RB_BASE);
	printf("adreno: %u: THE 3D CORE HAS POWER AND ANSWERS\n", step);
	return !space_faulted(&gmu_space);
}

/* ---- steps 18-21: 3D core SMMU, SQE+AQE, zap load, CP init, secure mode ------------------------------ */

#define CORE_STREAM             0
#define CORE_MATCH              0
#define CORE_RING_ADDRESS       0x01000000u
#define CORE_RING_SIZE          0x8000u
#define CORE_SQE_ADDRESS        0x01100000u
#define CORE_AQE_ADDRESS        0x01180000u
#define CORE_SCRATCH_ADDRESS    0x01200000u
#define CORE_PWRUP_ADDRESS      0x01210000u
#define ZAP_MEMORY              0x94e9a000ull   /* dt: gpu_microcode_region@94e9a000 */
#define ZAP_MEMORY_SIZE         0x2000u

#define CP_NOP                  0x10
#define CP_MEM_WRITE            0x3d
#define CP_ME_INIT              0x48
#define CP_THREAD_CONTROL       0x17
#define CP_SET_SECURE_MODE      0x66

static struct gpu_space core_space = { .name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT };
static struct gpu_block core_ring, core_sqe, core_aqe, core_scratch, core_pwrup;
static bool core_space_is_on, core_runs, zap_is_loaded;
#define RING_WORDS              (CORE_RING_SIZE / 4)
static uint32_t ring_at, ring_sent;

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

static void
ring(uint32_t word)
{
	((uint32_t *)core_ring.memory)[ring_at] = word;
	ring_at = (ring_at + 1) % RING_WORDS;
}

static void
ring_command(uint32_t command, uint32_t words)
{
	ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

static void
ring_register(uint32_t number, uint32_t value)
{
	ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	ring(value);
}

static void
ring_send(void)
{
	if (ring_at >= ring_sent) {
		clean_to_memory(core_ring.memory + 4 * ring_sent, 4 * (ring_at - ring_sent));
	} else {
		clean_to_memory(core_ring.memory + 4 * ring_sent, 4 * (RING_WORDS - ring_sent));
		clean_to_memory(core_ring.memory, 4 * ring_at);
	}
	ring_sent = ring_at;
	wr(gpu.base + A8XX_CP_RB_WPTR, ring_at);
}

static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	printf("adreno: %u: ring_run %s (wptr=%u)\n", step, what, ring_at);
	hold(true);
	ring_send();
	for (int i = 0; i < 20000 && (taken != ring_at || (status & ~1u)); i++) {
		sleep_us(100);
		taken = rd(gpu.base + A8XX_CP_RB_RPTR);
		status = rd(gpu.base + A8XX_RBBM_STATUS);
	}
	if (taken == ring_at && !(status & ~1u) && !space_faulted(&core_space)) {
		printf("adreno: %u: 3D core completed %s (rptr=%u)\n", step, what, taken);
		return true;
	}
	printf("adreno: %u: 3D core stalled on %s: rptr=%u/%u status=%#x int0=%#x cp_glob=%#x\n", step, what,
	    taken, ring_at, status, rd(gpu.base + A8XX_RBBM_INT_0_STATUS),
	    rd(gpu.base + A8XX_CP_INTERRUPT_STATUS_GLOBAL));
	space_faulted(&core_space);
	return false;
}

static bool
step_core_space(void)
{
	const uint8_t *sqe_fw, *aqe_fw;
	uint64_t sqe_sz = 0, aqe_sz = 0;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	announce("map 3D core ring, fw/gen80000_sqe.fw, fw/gen80000_aqe.fw, and scratch in SMMU context 0");
	sqe_fw = image_file("fw", "gen80000_sqe.fw", &sqe_sz);
	aqe_fw = image_file("fw", "gen80000_aqe.fw", &aqe_sz);
	if (sqe_fw == NULL || sqe_sz < 8 || aqe_fw == NULL || aqe_sz < 8) {
		return false;
	}
	if (!block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, PTE_CORE) ||
	    !block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)sqe_sz - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_aqe, CORE_AQE_ADDRESS, (uint32_t)aqe_sz - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 4096, PTE_CORE) ||
	    !block_new(&core_space, &core_pwrup, CORE_PWRUP_ADDRESS, 4096, PTE_CORE)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, sqe_fw + 4, sqe_sz - 4);
	to_memory(core_sqe.memory, core_sqe.size);
	memcpy((void *)core_aqe.memory, aqe_fw + 4, aqe_sz - 4);
	to_memory(core_aqe.memory, core_aqe.size);
	core_space_is_on = true;
	return space_on(&core_space, CORE_MATCH, CORE_STREAM);
}

static bool
zap_unload(void)
{
	uint64_t answer = ~0ull;

	return scm("pas_shutdown(zap)", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) == 0 &&
	       answer == 0;
}

static bool
step_zap_load(void)
{
	const uint8_t *segment = NULL;
	volatile uint8_t *memory;
	uint64_t size = 0, header = 0, answer = ~0ull;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	announce("authenticate and load gen80000_zap.mbn at 0x94e9a000");
	zap_unload();
	if (!zap_mdt_and_load(&header, &segment, &size) || segment == NULL || size == 0 || size > ZAP_MEMORY_SIZE) {
		return false;
	}
	if (scm("pas_init_image", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU, header, 0, &answer) != 0 ||
	    answer != 0) {
		zap_is_loaded = true;
		return true;
	}
	if (scm("pas_mem_setup", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, ZAP_MEMORY,
	    ZAP_MEMORY_SIZE, &answer) != 0 || answer != 0) {
		zap_is_loaded = true;
		return true;
	}
	memory = (volatile uint8_t *)ml_io_map_wcomb(ZAP_MEMORY, ZAP_MEMORY_SIZE);
	for (uint64_t i = 0; i < ZAP_MEMORY_SIZE; i++) {
		memory[i] = i < size ? segment[i] : 0;
	}
	settle();
	if (scm("pas_auth_and_reset", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) != 0 ||
	    answer != 0) {
		printf("adreno: %u: pas_auth_and_reset failed (%#llx)\n", step, answer);
		return false;
	}
	printf("adreno: %u: ZAP SHADER AUTHENTICATED\n", step);
	zap_is_loaded = true;
	return true;
}

static bool
step_core_start(void)
{
	if (!cx_ready() || !core_is_on || !core_space_is_on) {
		return false;
	}
	announce("program A8XX hw_init registers, start SQE, and send CP_ME_INIT");
	put(&gpu, "cp_aperture", A8XX_CP_APERTURE_CNTL_HOST, 0);
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gpu, "rbbm_gbif_halt", A8XX_RBBM_GBIF_HALT, 0);
	put(&gpu, "rbbm_secvid_tsb_cntl", A8XX_RBBM_SECVID_TSB_CNTL, 0);
	put64(&gpu, "rbbm_secvid_tsb_base", A8XX_RBBM_SECVID_TSB_BASE, 0);
	put(&gpu, "rbbm_secvid_tsb_size", A8XX_RBBM_SECVID_TSB_SIZE, 0);
	put(&gpu, "rbbm_perfctr_gpu_busy", A8XX_RBBM_PERFCTR_GPU_BUSY_MASK, 0xffffffff);
	put64(&gpu, "uche_cche_gmem_min", A8XX_UCHE_CCHE_GC_GMEM_MIN, 0x04000000ull);
	put64(&gpu, "sp_hlsq_gmem_min", A8XX_SP_HLSQ_GC_GMEM_MIN, 0x04000000ull);
	put64(&gpu, "uche_trap_base", A8XX_UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_write_thru", A8XX_UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_cche_trap", A8XX_UCHE_CCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_cche_wt", A8XX_UCHE_CCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put(&gpu, "rbbm_perfctr_cntl", A8XX_RBBM_PERFCTR_CNTL, 1);
	put(&gpu, "rbbm_qos", A8XX_RBBM_GBIF_CLIENT_QOS_CNTL, 0x22122212);
	put(&gpu, "uche_gbif", A8XX_UCHE_GBIF_GX_CONFIG, 0x010240e0);
	llcc_setup_gpu();
	put(&gpu, "uche_ways", A8XX_UCHE_CACHE_WAYS, 1u << 23);
	put(&gpu, "uche_mode", A8XX_UCHE_MODE_CNTL, 0x00080000);
	put(&gpu, "uche_cche_mode", A8XX_UCHE_CCHE_MODE_CNTL, 0x00001000);
	put(&gpu, "uche_cche_ways", A8XX_UCHE_CCHE_CACHE_WAYS, 0x00000800);
	put(&gpu, "uche_hw_dbg", A8XX_UCHE_HW_DBG_CNTL, 1u << 8);
	put(&gpu, "uche_varb", A8XX_UCHE_VARB_IDLE_TIMEOUT, 0x20);
	put(&gpu, "rbbm_nc", A8XX_RBBM_NC_MODE_CNTL, 1);
	put(&gpu, "rbbm_slice_nc", A8XX_RBBM_SLICE_NC_MODE_CNTL, 1);
	put(&gpu, "rbbm_slice_perf", A8XX_RBBM_SLICE_PERFCTR_CNTL, 1);
	put(&gpu, "rbbm_idle1", A8XX_RBBM_WAIT_IDLE_CLOCKS, 0x30);
	put(&gpu, "rbbm_idle2", A8XX_RBBM_WAIT_IDLE_CLOCKS2, 0x30);
	put(&gpu, "rbbm_p2s", A8XX_RBBM_CGC_P2S_CNTL, 0x40);
	put(&gpu, "sp_perf_mask", A8XX_SP_PERFCTR_SHADER_MASK, 0x3f);
	put(&gpu, "sp_chicken1", A8XX_SP_CHICKEN_BITS_1, (1u << 26) | (1u << 30));
	put(&gpu, "sp_chicken2", A8XX_SP_CHICKEN_BITS_2, (1u << 22) | (1u << 23));
	put(&gpu, "sp_chicken3", A8XX_SP_CHICKEN_BITS_3, 0x00300000);
	put(&gpu, "sp_hlsq_dp", A8XX_SP_HLSQ_TIMEOUT_DP, 0x80);
	put(&gpu, "sp_nc", A8XX_SP_NC_MODE_CNTL, (3u << 1));
	put(&gpu, "tpl1_dbg0", A8XX_TPL1_DBG_ECO_CNTL, 0x10000000);
	put(&gpu, "tpl1_dbg1", A8XX_TPL1_DBG_ECO_CNTL1, 0x04000724);
	put(&gpu, "tpl1_nc", A8XX_TPL1_NC_MODE_CNTL, (3u << 1));
	put(&gpu, "vsc_dbg", A8XX_VSC_KMD_DBG_ECO_CNTL, 1u << 11);
	put(&gpu, "uche_client_pf", A8XX_UCHE_CLIENT_PF, (1u << 7) | 1);
	put(&gpu, "rbbm_hang_cntl", A8XX_RBBM_INTERFACE_HANG_CNTL, (1u << 30) | 0xcfffffu);
	put(&gpu, "rbbm_slice_hang", A8XX_RBBM_SLICE_HANG_INT_CNTL, 1u << 30);

	static const uint32_t pipes[] = { PIPE_BR, PIPE_BV, PIPE_AQE0, PIPE_AQE1, PIPE_DDE_BR, PIPE_DDE_BV };
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		uint32_t pid = pipes[i];
		uint32_t apriv = (pid == PIPE_BR) ? 0x6fu : 0x0fu;
		wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, pid << 12);
		wr(gpu.base + A8XX_CP_APRIV_CNTL_PIPE, apriv);
		wr(gpu.base + A8XX_CP_INTERRUPT_MASK_PIPE, 0xffffffffu);
		wr(gpu.base + A8XX_CP_HW_FAULT_MASK_PIPE, 0x3ffu);
		if (pid == PIPE_BR || pid == PIPE_BV) {
			wr(gpu.base + A8XX_GRAS_DBG_ECO_CNTL, 0x00000800);
			wr(gpu.base + A8XX_GRAS_NC_MODE_CNTL, 3u << 5);
			wr(gpu.base + A8XX_PC_AUTO_VERTEX_STRIDE, 1);
			wr(gpu.base + A8XX_PC_VIS_STREAM_CNTL, 0x10010000);
			wr(gpu.base + A8XX_PC_CTX_STABILIZE_CNTL_1, 2);
			wr(gpu.base + A8XX_PC_CHICKEN_BITS_1, 3);
			wr(gpu.base + A8XX_PC_CHICKEN_BITS_2, 0x200);
			wr(gpu.base + A8XX_PC_CHICKEN_BITS_3, 0x00400000);
			wr(gpu.base + A8XX_PC_CHICKEN_BITS_4, 0x00500050);
			wr(gpu.base + A8XX_VFD_DBG_ECO_CNTL, 0x8000);
			wr(gpu.base + A8XX_VFD_CB_BV_THRESHOLD, 0x00500050);
			wr(gpu.base + A8XX_VFD_CB_BR_THRESHOLD, 0x00600060);
			wr(gpu.base + A8XX_VFD_CB_BUSY_REQ_CNT, 0x00200020);
			wr(gpu.base + A8XX_VFD_CB_LP_REQ_CNT, 0x00100020);
			wr(gpu.base + A8XX_VPC_FLATSHADE_MODE_CNTL, 1);
		}
		if (pid == PIPE_BR) {
			wr(gpu.base + A8XX_RB_CCU_CNTL, 0x00000068);
			wr(gpu.base + A8XX_RB_CCU_DBG_ECO_CNTL, 0x00002200);
			wr(gpu.base + A8XX_RB_CCU_NC_MODE_CNTL, 3u << 1);
			wr(gpu.base + A8XX_RB_RESOLVE_PREFETCH_CNTL, 7);
			wr(gpu.base + A8XX_RB_CMP_DBG_ECO_CNTL, 0x00004000);
			wr(gpu.base + A8XX_RB_CMP_NC_MODE_CNTL, (1u << 15));
			wr(gpu.base + A8XX_RB_CTX_GMEM_SAVE_RESTORE, 1);
		}
	}
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, 0);
	put(&gpu, "cp_int_glob_mask", A8XX_CP_INTERRUPT_MASK_GLOBAL, 0xffffffffu);
	put(&gpu, "rbbm_int0_mask", A8XX_RBBM_INT_0_MASK, 0xffffffffu);

	put64(&gpu, "cp_sqe_instr_base", A8XX_CP_SQE_INSTR_BASE, CORE_SQE_ADDRESS);
	put64(&gpu, "cp_aqe_instr_base_0", A8XX_CP_AQE_INSTR_BASE_0, CORE_AQE_ADDRESS);
	put64(&gpu, "cp_rb_base", A8XX_CP_RB_BASE, CORE_RING_ADDRESS);
	put(&gpu, "cp_rb_cntl", A8XX_CP_RB_CNTL, 12u | (2u << 8) | (1u << 27));

	core_runs = true;
	put(&gpu, "cp_sqe_cntl", A8XX_CP_SQE_CNTL, 1);
	sleep_ms(20);
	if (space_faulted(&core_space)) {
		return false;
	}
	ring_command(CP_THREAD_CONTROL, 1);
	ring(1u << 27);
	ring_command(CP_ME_INIT, 7);
	ring((1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8));
	ring(0x00000003);
	ring(0x20000000);
	ring(0x00000002);
	ring(CORE_PWRUP_ADDRESS);
	ring(0);
	ring(1u << 31);
	if (!ring_run("CP_ME_INIT")) {
		return false;
	}
	printf("adreno: %u: THE A8XX 3D CORE TAKES COMMANDS\n", step);
	return true;
}

static bool
step_core_commands(void)
{
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.memory;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	announce("leave secure mode and execute CP_MEM_WRITE");
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!ring_run("CP_SET_SECURE_MODE")) {
		return false;
	}
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, PIPE_BR << 12);
	wr(gpu.base + A8XX_RB_GC_GMEM_PROTECT, 0x02600000);
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, 0);
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS);
	ring(0);
	ring(0x600dc0de);
	if (!ring_run("CP_MEM_WRITE")) {
		return false;
	}
	to_memory(core_scratch.memory, 64);
	printf("adreno: %u: scratch reads %#x (expected 0x600dc0de)\n", step, scratch[0]);
	return scratch[0] == 0x600dc0de;
}

/* ---- shutdown and quiesce ---------------------------------------------------------------------------- */

static void
gx_off(void)
{
	if (gx_clkctl.base == 0) {
		need(&gx_clkctl);
	}
	uint32_t gx = rd(gx_clkctl.base + GX_CLKCTL_GDSCR);
	if (gx & GDSC_POWER_ON) {
		put(&gx_clkctl, "gx_clkctl_gdscr", GX_CLKCTL_GDSCR, gx | GDSC_SW_COLLAPSE);
		wait_for(&gx_clkctl, GX_CLKCTL_GDSCR, GDSC_POWER_ON, 0, 100);
	}
}

static void
stale_stop(void)
{
	need(&gmu);
	need(&rscc);
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	gx_off();
	if (!(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	if (smmu_layout()) {
		for (uint32_t m = 0; m < 3; m++) {
			put(&smmu, "smr", SMMU_SMR(m), 0);
			put(&smmu, "s2cr", SMMU_S2CR(m), SMMU_S2CR_FAULT);
			put(&smmu, "cb sctlr", (smmu_pages + m) * smmu_page + SMMU_CB_SCTLR, 0);
		}
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 && cx_is_on(); i++) {
		sleep_us(100);
	}
}

static void
core_bus_halt(bool for_good)
{
	if (for_good && gpu.base) {
		wr(gpu.base + A8XX_RBBM_GBIF_HALT, 1);
		for (int i = 0; i < 100000 && !(rd(gpu.base + A8XX_RBBM_GBIF_HALT_ACK) & 1); i++) {
		}
	}
	if (gbif.base) {
		wr(gbif.base + GBIF_HALT, 1);
		for (int i = 0; i < 100000 && !(rd(gbif.base + GBIF_HALT_ACK) & 1); i++) {
		}
		wr(gbif.base + GBIF_HALT, 2);
		for (int i = 0; i < 100000 && !(rd(gbif.base + GBIF_HALT_ACK) & 2); i++) {
		}
		if (!for_good) {
			wr(gbif.base + GBIF_HALT, 0);
		}
	}
}

static bool core_stuck;

static void
gpu_block_stop(void)
{
	uint32_t slumber[3] = { 0, 0, 0 };
	bool power_off = false;

	step = 0;
	newest_step = ~0u;
	if (core_runs && core_is_on) {
		core_bus_halt(core_stuck);
	}
	if (core_is_on) {
		put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, 1u << 31);
		core_is_on = false;
	}
	if (gmu_talks) {
		if (gmu_idle_call != NULL) {
		thread_call_cancel_wait(gmu_idle_call);
	}
	lck_mtx_lock(&gmu_dvfs_lock);
	hfi_send("slumber", HFI_PREPARE_SLUMBER, slumber, 3);
	lck_mtx_unlock(&gmu_dvfs_lock);
		wait_for(&gmu, GMU_AO_GPU_CX_BUSY_STATUS, 1u << 23, 0, 100);
		gmu_talks = false;
	}
	if (gmu_runs) {
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
		gx_off();
	}
	if (zap_is_loaded) {
		zap_unload();
		zap_is_loaded = false;
	}
	if (rsc_awake) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	rsc_awake = false;
	if (gmu_space_is_on) {
		space_faulted(&gmu_space);
		space_off(&gmu_space, GMU_MATCH);
		gmu_space_is_on = false;
		power_off = true;
	}
	if (core_space_is_on) {
		space_faulted(&core_space);
		space_off(&core_space, CORE_MATCH);
		core_space_is_on = core_runs = false;
	}
	if (power_off && gpucc_answers()) {
		put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
		for (int i = 0; i < 1000 && cx_is_on(); i++) {
			sleep_us(100);
		}
		cx_off = !cx_is_on();
	}
}

void
hakios_adreno_quiesce(void)
{
	if (cx_off) {
		return;
	}
	if (gmu_runs && gmu.base) {
		wr(gmu.base + GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
	}
	if (core_runs) {
		core_bus_halt(true);
		core_runs = false;
	}
	if (gmu_space_is_on && smmu.base) {
		wr(smmu.base + smmu_context(&gmu_space) + SMMU_CB_SCTLR, 0);
		gmu_space_is_on = false;
	}
	if (core_space_is_on && smmu.base) {
		wr(smmu.base + smmu_context(&core_space) + SMMU_CB_SCTLR, 0);
		core_space_is_on = false;
	}
}

/* ---- HakiosGPU C interface (drivers/gpu/hakios.gpu.cpp) ---------------------------------------------- */

#define GPU_CHIP_ID                  0x44030000ull
#define GPU_ADDRESSES_START          0x20000000ull
#define GPU_ADDRESSES_SIZE           0xe0000000ull
#define GPU_FENCE_AT                 0x40
#define GPU_BV_FENCE_AT              0x50
#define GPU_TIMES_AT                 0x400
#define GPU_TIMES                    64
#define A8XX_CP_ALWAYS_ON_COUNTER_REG 0x08e7
#define A8XX_CP_SCRATCH_GLOBAL2_REG  0x082c
#define A8XX_CP_IB1_BASE             GPU_WORD(0x0900)
#define A8XX_CP_IB1_REM_SIZE         GPU_WORD(0x0902)
#define A8XX_CP_IB2_BASE             GPU_WORD(0x0904)
#define A8XX_CP_IB2_REM_SIZE         GPU_WORD(0x0906)
#define CP_WAIT_TIMESTAMP            0x14
#define CP_WAIT_FOR_IDLE             0x26
#define CP_REG_TO_MEM                0x3e
#define CP_INDIRECT_BUFFER           0x3f
#define CP_EVENT_WRITE               0x46
#define CP_SET_MARKER                0x65
#define EVENT_CACHE_CLEAN            0x31
#define EVENT_WRITE_ENABLED          (1u << 27)
#define EVENT_IRQ                    (1u << 31)
#define GPU_IRQ_INTID                (32u + 0x12cu)  /* dt: kgsl_3d0_irq = SPI 0x12c, level-high */

static uint32_t gpu_irq_event;
static bool gpu_irq_attached;
static volatile bool gpu_recovering;
static uint32_t gpu_irq_storm;
static uint32_t gpu_irq_last_fence;
static uint64_t gpu_irq_hits;

static inline bool
gx_is_on(void)
{
	return gx_clkctl.base != 0 && (rd(gx_clkctl.base + GX_CLKCTL_GDSCR) & GDSC_POWER_ON) != 0;
}

static void
gpu_irq_handler(void *context, uint32_t intid)
{
	(void)context;
	(void)intid;
	if (gpu.base == 0 || gpu_recovering || !core_runs || !gx_is_on()) {
		gic_v3_spi_mask(GPU_IRQ_INTID);
		return;
	}
	uint32_t st = rd(gpu.base + A8XX_RBBM_INT_0_STATUS);
	if (st != 0) {
		wr(gpu.base + A8XX_RBBM_INT_CLEAR_CMD, st);
	}
	gpu_irq_hits++;
	uint32_t cur = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (cur == gpu_irq_last_fence) {
		if (++gpu_irq_storm > 2000) {
			/* Safety valve against unacknowledged level-IRQ storm */
			gic_v3_spi_mask(GPU_IRQ_INTID);
			gpu_irq_attached = false;
			thread_wakeup((event_t)&gpu_irq_event);
			return;
		}
	} else {
		gpu_irq_last_fence = cur;
		gpu_irq_storm = 0;
	}
	thread_wakeup((event_t)&gpu_irq_event);
}

static void
gpu_irq_start(void)
{
	uint32_t enable = 1;
	PE_parse_boot_argn("gpu_irq", &enable, sizeof(enable));
	if (!enable || gpu_irq_attached || gpu.base == 0) {
		return;
	}
	/* Clear any pending status and enable only CP_CACHE_FLUSH_TS + CP_SW + CP_HW_ERROR/AHB_ERROR */
	wr(gpu.base + A8XX_RBBM_INT_CLEAR_CMD, 0xffffffffu);
	wr(gpu.base + A8XX_RBBM_INT_0_MASK, (1u << 20) | (1u << 14));
	gpu_irq_storm = 0;
	gpu_irq_last_fence = 0;
	gpu_irq_hits = 0;
	kern_return_t kr = gic_v3_spi_attach(GPU_IRQ_INTID, false, gpu_irq_handler, NULL);
	if (kr == KERN_SUCCESS) {
		gpu_irq_attached = true;
		printf("adreno: GPU GIC SPI IRQ %u attached (level-high)\n", GPU_IRQ_INTID);
	} else {
		printf("adreno: GPU GIC SPI IRQ %u attach failed (kr=%d); falling back to polling\n", GPU_IRQ_INTID, kr);
	}
}

static void
gpu_irq_stop(void)
{
	if (gpu_irq_attached) {
		gpu_irq_attached = false;
		gic_v3_spi_detach(GPU_IRQ_INTID);
		thread_wakeup((event_t)&gpu_irq_event);
		printf("adreno: GPU GIC SPI IRQ %u detached (hits=%llu)\n", GPU_IRQ_INTID, gpu_irq_hits);
	}
}
#define EVENT_INVALIDATE_DEPTH       0x18
#define EVENT_INVALIDATE_COLOR       0x19
#define CP_SET_THREAD_BR             1u
#define CP_SET_THREAD_BV             2u
#define CP_SET_THREAD_BOTH           3u
#define HAKIOS_SOC_BASE              0x00400000ul

static bool gpu_kept;
static uint32_t gpu_fence;
static uint32_t gpu_timed;
static uint64_t gpu_ticks;
static uint32_t gpu_timed_count;
static uint32_t gpu_timed_by[7];
static uint32_t gpu_exact = 0;
static uint32_t gpu_smmu_cached = 1;
static uint32_t gpu_smmu_2m = 0;
static uint32_t gpu_tlb_batch = 0;
static bool smmu_tlb_dirty;
static uint64_t smmu_blocks_mapped;
uint32_t gpu_log;
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern vm_offset_t pe_arm_get_soc_base_phys(void);
static struct {
	uint64_t start, size;
} gpu_free[1024];
static unsigned gpu_free_count;

extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);

static void
gpu_reset_state(void)
{
	gpu_free[0].start = GPU_ADDRESSES_START;
	gpu_free[0].size = GPU_ADDRESSES_SIZE;
	gpu_free_count = 1;
	bzero((void *)core_scratch.memory, 4096);
	to_memory(core_scratch.memory, 4096);
	gpu_fence = 0;
	gpu_timed = 0;
	gpu_ticks = 0;
	gpu_timed_count = 0;
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
}

bool
hakios_gpu_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);

	to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

void
hakios_gpu_wait_event(uint32_t fence, uint32_t poll_us)
{
	/* Adaptive 40 us micro-spin avoids ~100 us scheduler+IRQ round-trip on short GPU submits. */
	uint64_t spin_end;
	clock_interval_to_deadline(40, NSEC_PER_USEC, &spin_end);
	while (mach_absolute_time() < spin_end) {
		if (hakios_gpu_done(fence)) {
			return;
		}
		__asm__ volatile ("yield");
		sleep_us(2);
	}
	if (gpu_irq_attached) {
		uint64_t deadline;
		clock_interval_to_deadline(2000, NSEC_PER_USEC, &deadline);
		assert_wait_deadline((event_t)&gpu_irq_event, THREAD_UNINT, deadline);
		if (hakios_gpu_done(fence)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return;
		}
		thread_block(THREAD_CONTINUE_NULL);
		return;
	}
	delay_for_interval(poll_us, NSEC_PER_USEC);
}

void
hakios_gpu_stop(void)
{
	if (gpu_kept) {
		uint32_t waited = 0;

		gpu_kept = false;
		quiet = false;
		while (!hakios_gpu_done(gpu_fence) && waited < 5000) {
			sleep_us(100);
			waited++;
		}
		core_stuck = !hakios_gpu_done(gpu_fence);
		gpu_irq_stop();
		if (llcc_active && gbif.base != 0) {
			wr(gbif.base + GBIF_SCACHE_CNTL0, 0);
			wr(gbif.base + GBIF_SCACHE_CNTL1, 0);
			llcc_active = false;
		}
		printf("adreno: the run is about to end: the GPU is given back (%s after %u us; smmu_2m_blocks=%llu)\n",
		    core_stuck ? "STILL AT WORK" : "it had finished what it was given", 100 * waited, smmu_blocks_mapped);
		gpu_block_stop();
	}
}

void
hakios_adreno_stop(void)
{
	uint32_t dirty = 0;

	if (gpu_kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty)) {
		HakiosGPUStop();
	}
}

void hakios_adreno_minute(void) {}

bool
hakios_gpu_ready(void)
{
	return gpu_kept;
}

bool
hakios_gpu_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01:
	case 0x06:
	case 0x08:
	case 0x09:
	case 0x0a:
	case 0x11:
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE (freedreno_devices.py: Adreno 825 = 2432 KB) */
		*value = 2432 * 1024;
		return true;
	case 0x03:                              /* CHIP_ID | speed_bin */
		*value = GPU_CHIP_ID | ((uint64_t)speed_bin << 32);
		return true;
	case 0x04:                              /* MAX_FREQ */
		*value = core_khz * 1000ull;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = 16;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = 1;
		return true;
	default:
		return false;
	}
}

uint64_t
hakios_gpu_address(uint64_t size)
{
	size = (size + 0xffff) & ~0xffffull;
	if (gpu_smmu_2m && size >= SMMU_BLOCK_SIZE) {
		for (unsigned i = 0; i < gpu_free_count; i++) {
			uint64_t start = gpu_free[i].start;
			uint64_t end = start + gpu_free[i].size;
			uint64_t aligned = (start + SMMU_BLOCK_MASK) & ~SMMU_BLOCK_MASK;
			if (aligned + size <= end) {
				uint64_t lead = aligned - start;
				uint64_t tail = end - (aligned + size);
				if (lead == 0 && tail == 0) {
					memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
				} else if (lead == 0) {
					gpu_free[i].start = aligned + size;
					gpu_free[i].size = tail;
				} else if (tail == 0) {
					gpu_free[i].size = lead;
				} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
					memmove(&gpu_free[i + 2], &gpu_free[i + 1], (gpu_free_count++ - i - 1) * sizeof(gpu_free[0]));
					gpu_free[i].size = lead;
					gpu_free[i + 1].start = aligned + size;
					gpu_free[i + 1].size = tail;
				} else {
					continue;
				}
				return aligned;
			}
		}
	}
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= size) {
			uint64_t address = gpu_free[i].start;

			gpu_free[i].start += size;
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			return address;
		}
	}
	return 0;
}

void
hakios_gpu_address_free(uint64_t address, uint64_t size)
{
	unsigned at;

	size = (size + 0xffff) & ~0xffffull;
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		printf("adreno: the addresses %#llx (%#llx bytes) are free already: not given back again\n", address, size);
		return;
	}
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	}
}

static void
smmu_flush_tlb(void)
{
	uint32_t context = smmu_context(&core_space);

	wr(smmu.base + context + SMMU_CB_TLBIASID, core_space.context);
	wr(smmu.base + context + SMMU_CB_TLBSYNC, 1);
	for (int i = 0; i < 1000 && (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
	}
	smmu_tlb_dirty = false;
}

bool
hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	return space_map(&core_space, address, phys,
	    PTE_CORE | (gpu_smmu_cached ? PTE_CACHED : 0) | (read_only ? PTE_READ_ONLY : 0));
}

bool
hakios_gpu_map_range(uint64_t address, uint64_t phys, uint64_t size, bool read_only, bool uncached)
{
	uint64_t attrs = PTE_CORE | ((gpu_smmu_cached && !uncached) ? PTE_CACHED : 0) | (read_only ? PTE_READ_ONLY : 0);
	uint64_t offset = 0;

	while (offset < size) {
		if (gpu_smmu_2m && (size - offset) >= SMMU_BLOCK_SIZE &&
		    (((address + offset) | (phys + offset)) & SMMU_BLOCK_MASK) == 0) {
			if (space_map_block(&core_space, address + offset, phys + offset, attrs)) {
				smmu_blocks_mapped++;
				offset += SMMU_BLOCK_SIZE;
				continue;
			}
		}
		if (!space_map(&core_space, address + offset, phys + offset, attrs)) {
			return false;
		}
		offset += 4096;
	}
	return true;
}

void
hakios_gpu_mapped(void)
{
	space_commit(&core_space);
	if (smmu_tlb_dirty) {
		smmu_flush_tlb();
	}
}

void
hakios_gpu_unmap(uint64_t address, uint64_t size)
{
	uint64_t offset = 0;

	while (offset < size) {
		if (gpu_smmu_2m && (size - offset) >= SMMU_BLOCK_SIZE &&
		    ((address + offset) & SMMU_BLOCK_MASK) == 0 &&
		    space_is_block(&core_space, address + offset)) {
			space_map_block(&core_space, address + offset, 0, 0);
			offset += SMMU_BLOCK_SIZE;
			continue;
		}
		space_map(&core_space, address + offset, 0, 0);
		offset += 4096;
	}
	space_commit(&core_space);
	if (gpu_tlb_batch) {
		smmu_tlb_dirty = true;
	} else {
		smmu_flush_tlb();
	}
}

void
hakios_gpu_to_memory(void *start, uint64_t size)
{
	to_memory((vm_offset_t)start, size);
}

uint32_t
hakios_gpu_last(void)
{
	return gpu_fence;
}

static void
ring_time(uint32_t fence, uint32_t end)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(A8XX_CP_ALWAYS_ON_COUNTER_REG | (2u << 18) | (1u << 30));
	ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	ring(0);
}

static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	to_memory(core_scratch.memory + GPU_FENCE_AT, 4);
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (done == gpu_timed) {
		return;
	}
	if (done - gpu_timed >= GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;
		to_memory(core_scratch.memory + GPU_TIMES_AT, 16u * GPU_TIMES);
	} else {
		uint32_t cur = gpu_timed;
		while (cur != done) {
			uint32_t slot = ++cur % GPU_TIMES;
			to_memory(core_scratch.memory + GPU_TIMES_AT + 16u * slot, 16);
		}
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				hakios_tl("tl: q %u took %llu\n", gpu_timed, ticks * 10 / 192);
			}
			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			gpu_timed_count++;
			__atomic_add_fetch(&gmu_gov_busy_ticks, ticks, __ATOMIC_RELAXED);
			if (ticks > __atomic_load_n(&gmu_gov_longest_ticks, __ATOMIC_RELAXED)) {
				__atomic_store_n(&gmu_gov_longest_ticks, ticks, __ATOMIC_RELAXED);
			}
		}
	}
}

void
hakios_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

uint32_t
hakios_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted = 48 + 4 * count, room = 0;

	if (!core_runs || !gx_is_on()) {
		return 0;
	}
	gmu_note_submit();
	if (smmu_tlb_dirty) {
		smmu_flush_tlb();
	}

	for (int i = 0; i < 200000; i++) {
		room = (rd(gpu.base + A8XX_CP_RB_RPTR) + RING_WORDS - ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(10);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_times();
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BR);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_DEPTH);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_COLOR);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BOTH);
	ring_command(CP_SET_MARKER, 1);
	ring(0x101);
	ring_time(gpu_fence, 0);
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
	}
	if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);
	}
	ring_time(gpu_fence, 1);
	ring_register(A8XX_CP_SCRATCH_GLOBAL2_REG, gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BV);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED);
	ring(CORE_SCRATCH_ADDRESS + GPU_BV_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BR);
	ring_command(CP_WAIT_TIMESTAMP, 4);
	ring(0);
	ring(CORE_SCRATCH_ADDRESS + GPU_BV_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED | (gpu_irq_attached ? EVENT_IRQ : 0u));
	ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BOTH);
	ring_send();
	return gpu_fence;
}

void
hakios_gpu_report(const char *why)
{
	uint32_t context = smmu_context(&core_space);
	uint32_t br_fault, br_int, br_prot, bv_fault, bv_int, bv_prot;
	uint64_t ib1_base, ib2_base;
	uint32_t ib1_rem, ib2_rem;

	if (!gx_is_on()) {
		printf("adreno: gpu: %s: GX GDSC is OFF (fence %u, done %u, bv %u)\n", why, gpu_fence,
		    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT),
		    *(volatile uint32_t *)(core_scratch.memory + GPU_BV_FENCE_AT));
		if (space_faulted(&core_space)) {
			wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);
		}
		return;
	}
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, PIPE_BR << 12);
	br_fault = rd(gpu.base + A8XX_CP_HW_FAULT_STATUS_PIPE);
	br_int = rd(gpu.base + A8XX_CP_INTERRUPT_STATUS_PIPE);
	br_prot = rd(gpu.base + A8XX_CP_PROTECT_STATUS_PIPE);
	ib1_base = ((uint64_t)rd(gpu.base + A8XX_CP_IB1_BASE + 4) << 32) | rd(gpu.base + A8XX_CP_IB1_BASE);
	ib1_rem = rd(gpu.base + A8XX_CP_IB1_REM_SIZE);
	ib2_base = ((uint64_t)rd(gpu.base + A8XX_CP_IB2_BASE + 4) << 32) | rd(gpu.base + A8XX_CP_IB2_BASE);
	ib2_rem = rd(gpu.base + A8XX_CP_IB2_REM_SIZE);
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, PIPE_BV << 12);
	bv_fault = rd(gpu.base + A8XX_CP_HW_FAULT_STATUS_PIPE);
	bv_int = rd(gpu.base + A8XX_CP_INTERRUPT_STATUS_PIPE);
	bv_prot = rd(gpu.base + A8XX_CP_PROTECT_STATUS_PIPE);
	wr(gpu.base + A8XX_CP_APERTURE_CNTL_HOST, 0);

	printf("adreno: gpu: %s: submission %u is the last, the core has done %u (bv %u); ring: read %u, written %u; "
	    "status %#x, int0 %#x, cp_glob %#x\n", why, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT),
	    *(volatile uint32_t *)(core_scratch.memory + GPU_BV_FENCE_AT),
	    rd(gpu.base + A8XX_CP_RB_RPTR), ring_at,
	    rd(gpu.base + A8XX_RBBM_STATUS), rd(gpu.base + A8XX_RBBM_INT_0_STATUS),
	    rd(gpu.base + A8XX_CP_INTERRUPT_STATUS_GLOBAL));
	printf("adreno: gpu:   BR fault %#x int %#x prot %#x IB1 %#llx/%u IB2 %#llx/%u | BV fault %#x int %#x prot %#x\n",
	    br_fault, br_int, br_prot, ib1_base, ib1_rem, ib2_base, ib2_rem, bv_fault, bv_int, bv_prot);
	if (space_faulted(&core_space)) {
		wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);
	}
}

bool
hakios_gpu_recover(void)
{
	uint32_t recover = 1;
	PE_parse_boot_argn("gpu_recover", &recover, sizeof(recover));
	if (!recover || !gpu_kept || !cx_ready() || !gmu_talks) {
		return false;
	}
	printf("adreno: gpu_recover: full GMU + GX reset for Adreno 825 (fence %u)...\n", gpu_fence);
	gpu_recovering = true;
	__asm__ volatile ("dsb sy" ::: "memory");
	if (gpu_irq_attached) {
		gic_v3_spi_mask(GPU_IRQ_INTID);
	}
	bool was_quiet = quiet;
	quiet = true;
	core_bus_halt(true);
	put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, 1u << 31);
	for (int i = 0; i < 500 && (rd(gx_clkctl.base + GX_CLKCTL_GDSCR) & GDSC_POWER_ON); i++) {
		sleep_us(100);
	}
	/* Full CM3 reset + force GX GDSC off + put RSCC into ASLEEP (matching stale_stop / a6xx_gmu_force_off)
	 * so GMU PwrIdleStateMgrStart sees clean GX-off / RSCC-asleep state. */
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	sleep_us(100);
	gx_off();
	if (rscc.base != 0 && !(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	gmu_runs = false;
	gmu_talks = false;
	core_is_on = false;
	core_runs = false;
	hfi_number = 0;
	uint32_t context = smmu_context(&core_space);
	wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);
	smmu_flush_tlb();
	bzero((void *)gmu_hfi.memory, 4096);
	to_memory(gmu_hfi.memory, 4096);
	bzero((void *)core_ring.memory, CORE_RING_SIZE);
	to_memory(core_ring.memory, CORE_RING_SIZE);
	ring_at = 0;
	bool ok = step_gmu_start() && step_gmu_queues() && step_core_power() && step_core_start() && step_core_commands();
	quiet = was_quiet;
	if (!ok) {
		gpu_recovering = false;
		printf("adreno: gpu_recover: full GMU+GX restart failed (gmu_runs=%d gmu_talks=%d)\n",
		    gmu_runs, gmu_talks);
		return false;
	}
	*(volatile uint32_t *)(core_scratch.memory + GPU_BV_FENCE_AT) = gpu_fence;
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	to_memory(core_scratch.memory, 4096);
	gpu_timed = gpu_fence;
	gpu_irq_storm = 0;
	gpu_irq_last_fence = gpu_fence;
	if (gpu_irq_attached) {
		wr(gpu.base + A8XX_RBBM_INT_CLEAR_CMD, 0xffffffffu);
		wr(gpu.base + A8XX_RBBM_INT_0_MASK, (1u << 20) | (1u << 14));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	gpu_recovering = false;
	if (gpu_irq_attached) {
		gic_v3_spi_unmask(GPU_IRQ_INTID);
	}
	thread_wakeup((event_t)&gpu_irq_event);
	printf("adreno: gpu_recover: Adreno 825 GX reset complete, advanced fence to %u\n", gpu_fence);
	return true;
}

static bool
step_gpu_submit(void)
{
	vm_offset_t ib_va = 0;
	uint64_t ib_iova = 0;
	uint32_t words = 4, fence = 0;
	uint64_t us = 0;
	uint32_t subs = 0, by[7] = { 0 };
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.memory;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	announce("test HakiosGPU address, map, submit (IB + CACHE_FLUSH + timestamp), unmap");
	gpu_reset_state();
	if (kmem_alloc(kernel_map, &ib_va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return false;
	}
	ib_iova = hakios_gpu_address(4096);
	if (ib_iova == 0 || !hakios_gpu_map(ib_iova, kvtophys(ib_va), true)) {
		if (ib_iova != 0) {
			hakios_gpu_address_free(ib_iova, 4096);
		}
		kmem_free(kernel_map, ib_va, PAGE_SIZE);
		return false;
	}
	hakios_gpu_mapped();

	uint32_t *ib = (uint32_t *)ib_va;
	ib[0] = (7u << 28) | 3 | (odd_parity(3) << 15) | (CP_MEM_WRITE << 16) | (odd_parity(CP_MEM_WRITE) << 23);
	ib[1] = CORE_SCRATCH_ADDRESS + 8;
	ib[2] = 0;
	ib[3] = 0x12345678u;
	hakios_gpu_to_memory(ib, 4096);

	fence = hakios_gpu_submit(&ib_iova, &words, 1);
	if (fence == 0) {
		hakios_gpu_report("ring full in self-test");
		hakios_gpu_unmap(ib_iova, 4096);
		hakios_gpu_address_free(ib_iova, 4096);
		kmem_free(kernel_map, ib_va, PAGE_SIZE);
		return false;
	}
	for (int i = 0; i < 20000 && !hakios_gpu_done(fence); i++) {
		sleep_us(100);
	}
	to_memory(core_scratch.memory, 4096);
	bool ok = hakios_gpu_done(fence) && scratch[2] == 0x12345678u;
	hakios_gpu_worked(&us, &subs, by);
	if (!ok) {
		hakios_gpu_report("self-test timeout/mismatch");
	}
	printf("adreno: %u: submit fence=%u done=%d val=%#x worked=%llu us (%u subs)\n",
	    step, fence, hakios_gpu_done(fence) ? 1 : 0, scratch[2], us, subs);
	uint32_t test_recover = 0;
	PE_parse_boot_argn("gpu_test_recover", &test_recover, sizeof(test_recover));
	if (ok && test_recover) {
		printf("adreno: gpu_test_recover=1: forcing hakios_gpu_recover() and re-testing submit...\n");
		bool was_kept = gpu_kept;
		gpu_kept = true;
		bool rec_ok = hakios_gpu_recover();
		gpu_kept = was_kept;
		if (rec_ok) {
			scratch[2] = 0;
			to_memory(core_scratch.memory, 4096);
			ib[3] = 0x87654321u;
			hakios_gpu_to_memory(ib, 4096);
			uint32_t fence2 = hakios_gpu_submit(&ib_iova, &words, 1);
			for (int i = 0; i < 20000 && fence2 != 0 && !hakios_gpu_done(fence2); i++) {
				sleep_us(100);
			}
			to_memory(core_scratch.memory, 4096);
			bool post_ok = fence2 != 0 && hakios_gpu_done(fence2) && scratch[2] == 0x87654321u;
			printf("adreno: gpu_test_recover: post-recovery submit fence=%u done=%d val=%#x (%s)\n",
			    fence2, fence2 != 0 && hakios_gpu_done(fence2) ? 1 : 0, scratch[2],
			    post_ok ? "PASS" : "FAIL");
			ok = ok && post_ok;
		} else {
			printf("adreno: gpu_test_recover: hakios_gpu_recover() FAILED\n");
			ok = false;
		}
	}
	hakios_gpu_unmap(ib_iova, 4096);
	hakios_gpu_address_free(ib_iova, 4096);
	kmem_free(kernel_map, ib_va, PAGE_SIZE);
	return ok && !space_faulted(&core_space);
}

static bool
start_by_itself(void)
{
	static const char *const files[] = { "gen80600_gmu.bin", "gen80000_sqe.fw", "gen80000_aqe.fw", "gen80000_zap.mbn" };
	const char *missing = NULL;
	uint64_t size = 0;
	int disk = -1;

	if (pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE) {
		printf("adreno: THE GPU IS NOT STARTED: gpu=1 is for the phone, and this is not it\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]) && missing == NULL; i++) {
		if (hakios_image_file("fw", files[i], &size, &disk) == NULL) {
			missing = files[i];
		}
	}
	if (missing != NULL) {
		printf("adreno: THE GPU IS NOT STARTED: missing fw/%s in small image (fw-gpu/); using software renderer\n",
		    missing);
		return false;
	}
	return true;
}

static bool (*const steps[])(void) = {
	step_outside, step_fuses, step_gpucc, step_cx_power, step_clocks, step_first_words, step_rscc, step_smmu,
	step_smmu_context, step_gmu_memory, step_trustzone, step_zap_signature, step_gmu_space, step_gmu_firmware,
	step_gmu_start, step_gmu_queues, step_core_power, step_core_space, step_zap_load, step_core_start,
	step_core_commands, step_gpu_submit,
};
#define STEPS ((uint32_t)(sizeof(steps) / sizeof(steps[0])))

void
hakios_adreno_init(void)
{
	uint32_t only = 0, done = 0, keep = 0;

	if (!PE_parse_boot_argn("adreno", &last_step, sizeof(last_step))) {
		if (!(PE_parse_boot_argn("gpu", &only, sizeof(only)) && only) || !start_by_itself()) {
			return;
		}
		uint32_t test_rec = 0;
		PE_parse_boot_argn("gpu_test_recover", &test_rec, sizeof(test_rec));
		last_step = test_rec ? 22 : 21;
		skip_steps = (1u << 10) | (1u << 11) | (1u << 12);
		pause_ms = 0;
		watch_seconds = 0;
		keep = 1;
	}
	PE_parse_boot_argn("adreno_skip", &skip_steps, sizeof(skip_steps));
	if (PE_parse_boot_argn("adreno_only", &only, sizeof(only)) && only > 0 && only <= STEPS) {
		last_step = only;
		skip_steps = ~(1u << only);
	}
	PE_parse_boot_argn("adreno_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("adreno_fine", &fine, sizeof(fine));
	if (last_step == 0) {
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	PE_parse_boot_argn("adreno_watch", &watch_seconds, sizeof(watch_seconds));
	for (newest_step = last_step; newest_step > 0 && (skip_steps & (1u << newest_step)); newest_step--) {
	}

	printf("adreno(onyx): steps 1..%u, skip=%#x, newest=%u, pause=%u ms%s\n", last_step, skip_steps, newest_step,
	    pause_ms, fine ? " (fine)" : "");
	for (step = 1; step <= last_step; step++) {
		if (skip_steps & (1u << step)) {
			continue;
		}
		if (!steps[step - 1]()) {
			printf("adreno: step %u: FAILED\n", step);
			break;
		}
		printf("adreno: step %u: done\n", step);
		done = step;
	}
	PE_parse_boot_argn("adreno_keep", &keep, sizeof(keep));
	if (keep) {
		if (done >= 21 && core_runs) {
			gpu_reset_state();
			PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
			PE_parse_boot_argn("gpu_smmu_cached", &gpu_smmu_cached, sizeof(gpu_smmu_cached));
			PE_parse_boot_argn("gpu_smmu_2m", &gpu_smmu_2m, sizeof(gpu_smmu_2m));
			PE_parse_boot_argn("gpu_tlb_batch", &gpu_tlb_batch, sizeof(gpu_tlb_batch));
			PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
			gpu_kept = true;
			quiet = true;
			gpu_irq_start();
			printf("adreno: THE GPU STAYS ON for the system to draw with: the service HakiosGPU\n");
			HakiosGPUStart();
			return;
		}
		printf("adreno: not kept: steps did not reach a running 3D core\n");
	}
	for (uint32_t s = 1; s <= watch_seconds; s++) {
		sleep_ms(1000);
		printf("adreno: alive %u s after step %u; %s\n", s, done, last_write);
	}
	gpu_block_stop();
	if (PE_parse_boot_argn("adreno_return", &only, sizeof(only)) && only) {
		printf("adreno: returning to loader (adreno_return)\n");
		loader_return();
	}
	printf("adreno: over; system continues\n");
}
