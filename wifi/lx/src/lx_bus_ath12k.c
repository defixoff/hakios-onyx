/*
 * Bus glue for Linux 7.0 ath12k (Wi-Fi 7, QCC2072 / WCN7750 "peach" over WPSS iPCIe)
 * on HakiOS / XNU via wifi/lx. Exports lx_prepare, lx_start, lx_stop, lx_transmit.
 */
#define LX_QMI_AS_IT_IS
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/mm.h>
#include <linux/soc/qcom/qmi.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>
#include <stdarg.h>

#include "core.h"
#include "hif.h"
#include "ce.h"
#include "hal.h"
#include "dp.h"
#include "qmi.h"
#include "debug.h"
#include "wifi7/hw.h"
#include "wifi7/core.h"
#include "dp_mon.h"
#include "wifi7/dp.h"
#include "wifi7/mhi.h"
#include "lx_os.h"
#include "lx.h"

/* ---- Missing tiny LinuxKPI helpers required by ath12k 7.0 ------------------------------------ */

bool linux_rcu_read_lock_held(unsigned type) { (void)type; return true; }

struct sk_buff *
linuxkpi_skb_copy(const struct sk_buff *skb, gfp_t gfp)
{
	struct sk_buff *n;
	unsigned int headerlen;

	if (skb == NULL)
		return NULL;
	headerlen = skb_headroom(skb);
	n = __dev_alloc_skb(headerlen + skb->len + 64, gfp);
	if (n == NULL)
		return NULL;
	skb_reserve(n, headerlen);
	memcpy(skb_put(n, skb->len), skb->data, skb->len);
	n->protocol = skb->protocol;
	n->priority = skb->priority;
	memcpy(n->cb, skb->cb, sizeof(n->cb));
	return n;
}

static struct ath12k_base *volatile driver;
struct lx_ww_item {
	struct work_struct w;
	struct wiphy *wiphy;
	struct wiphy_work *ww;
};

static void lx_ww_run(struct work_struct *w)
{
	struct lx_ww_item *it = container_of(w, struct lx_ww_item, w);
	struct wiphy *wiphy = it->wiphy;
	struct wiphy_work *ww = it->ww;
	kfree(it);
	if (ww && ww->fn)
		ww->fn(wiphy, ww);
}

void linuxkpi_wiphy_work_queue(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct lx_ww_item *it;
	if (!work || !work->fn)
		return;
	it = kzalloc(sizeof(*it), GFP_ATOMIC);
	if (!it)
		return;
	INIT_WORK(&it->w, lx_ww_run);
	it->wiphy = wiphy;
	it->ww = work;
	if (driver && driver->workqueue) queue_work(driver->workqueue, &it->w); else kfree(it);
}

void linuxkpi_wiphy_work_cancel(struct wiphy *wiphy, struct wiphy_work *work)
{
	(void)wiphy; (void)work;
}

void linuxkpi_wiphy_work_flush(struct wiphy *wiphy, struct wiphy_work *work)
{
	(void)wiphy; (void)work;
}

void si_meminfo(struct sysinfo *val)
{
	if (!val)
		return;
	memset(val, 0, sizeof(*val));
	val->totalram = 4UL * 1024 * 1024;
	val->mem_unit = 4096;
}

void sx_sysinit(const void *arg) { (void)arg; }

const struct property *of_find_property(const struct device_node *np, const char *name, int *lenp)
{
	(void)np; (void)name;
	if (lenp) *lenp = 0;
	return NULL;
}

struct device_node *of_parse_phandle(const struct device_node *np, const char *phandle_name, int index)
{
	(void)np; (void)phandle_name; (void)index;
	return NULL;
}

int of_property_read_string(const struct device_node *np, const char *name, const char **out)
{
	(void)np; (void)name; (void)out;
	return -EINVAL;
}

int of_reserved_mem_region_to_resource(const struct device_node *np, unsigned int index, struct resource *res)
{
	(void)np; (void)index; (void)res;
	return -EINVAL;
}

int linuxkpi_device_get_mac_address(struct device *dev, char *address)
{
	(void)dev;
	if (lx_os_radio_address((unsigned char *)address))
		return 0;
	address[0] = 0x02; address[1] = 0x77; address[2] = 0x50;
	address[3] = 0x00; address[4] = 0x00; address[5] = 0x01;
	return 0;
}

/* MHI config symbols referenced by wifi7/hw.c */
const struct mhi_controller_config ath12k_wifi7_mhi_config_qcn9274 = { 0 };
const struct mhi_controller_config ath12k_wifi7_mhi_config_wcn7850 = { 0 };

/* ---- ath12k logging -------------------------------------------------------------------------- */

extern unsigned int ath12k_debug_mask;

extern void hakios_wifi_diag(void);
static void lx_ath12k_diag_wmi(void);

static void
driver_says(const char *kind, const char *format, va_list list)
{
	char line[512];
	int n = vsnprintf(line, sizeof(line), format, list);
	if (n > 0 && n < (int)sizeof(line) && line[n - 1] == '\n')
		line[n - 1] = 0;
	lx_tell("ath12k%s: %s\n", kind, line);
	if (strncmp(line, "wmi command", 11) == 0 && driver != NULL) {
		lx_ath12k_diag_wmi();
	}
}

void ath12k_info(struct ath12k_base *ab, const char *format, ...)
{
	va_list list; (void)ab;
	va_start(list, format); driver_says("", format, list); va_end(list);
}

void __ath12k_warn(struct device *dev, const char *format, ...)
{
	va_list list; (void)dev;
	va_start(list, format); driver_says(" WARN", format, list); va_end(list);
}

void ath12k_err(struct ath12k_base *ab, const char *format, ...)
{
	va_list list; (void)ab;
	va_start(list, format); driver_says(" ERR", format, list); va_end(list);
}

void __ath12k_dbg(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *format, ...)
{
	va_list list; (void)ab;
	if (!(ath12k_debug_mask & mask))
		return;
	va_start(list, format); driver_says(" dbg", format, list); va_end(list);
}

void ath12k_dbg_dump(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *msg,
    const char *prefix, const void *buf, size_t len)
{
	(void)ab; (void)mask; (void)msg; (void)prefix; (void)buf; (void)len;
}

/* ---- WCN7750 / WPSS iPCIe static 2 MB BAR0 windowing & MSI/polling --------------------------- */

#define BAR0_PA_DEFAULT   0x41e00000ULL
#define BAR0_SIZE_DEFAULT 0x00200000UL
#define WINDOW_START      0x00080000U
#define WINDOW_RANGE_MASK 0x0007ffffU
#define WINDOW_2_START    0x00100000U
#define UMAC_BASE         0x00a00000U
#define CE_BASE           0x01b80000U
#define DATA_BUDGET       64

struct bus_state {
	struct ath12k_base *ab;
	volatile bool running;
	volatile bool data;
	volatile bool quiet;
	bool use_irq;
	uint32_t msi_low, msi_high;
	unsigned msi_base_data;
	unsigned ce_irqs[CE_COUNT_MAX];
	unsigned dp_irqs[ATH12K_EXT_IRQ_GRP_NUM_MAX];
	int ce_irq_count;
	int dp_irq_count;
	unsigned long irq_ce_hits;
	unsigned long irq_dp_hits;
	unsigned long poll_ticks;
};

static struct bus_state bus;

static void
lx_ath12k_diag_wmi(void)
{
	int cred = -1;
	enum ath12k_htc_ep_id eid = driver->wmi_ab.wmi[0].eid;
	if (eid < ATH12K_HTC_EP_COUNT)
		cred = driver->htc.endpoint[eid].tx_credits;
	lx_tell("ath12k: diag: ce_hits=%lu dp_hits=%lu wmi_eid=%d tx_credits=%d\n",
	    bus.irq_ce_hits, bus.irq_dp_hits, (int)eid, cred);
	hakios_wifi_diag();
}
static struct device radio_dev;
static bool stayed_up;
static volatile bool host_cap_sent;
static volatile bool mem_ready_seen;

static u32
window_offset(u32 offset)
{
	if (offset < WINDOW_START)
		return offset;
	if ((offset & ~WINDOW_RANGE_MASK) == UMAC_BASE)
		return WINDOW_START + (offset & WINDOW_RANGE_MASK);
	if ((offset & ~WINDOW_RANGE_MASK) == CE_BASE)
		return WINDOW_2_START + (offset & WINDOW_RANGE_MASK);
	return 0xffffffffu;
}

static u32
bus_read32(struct ath12k_base *ab, u32 offset)
{
	u32 mapped;
	if (bus.quiet || ab->mem == NULL)
		return 0;
	mapped = window_offset(offset);
	if (mapped == 0xffffffffu || mapped + 4 > ab->mem_len) {
		if (!(offset >= 0x100000u && offset < 0x140000u))
			lx_tell("ath12k: bus_read32 out-of-window offset=%#x\n", offset);
		return 0;
	}
	return *(volatile u32 *)((u8 *)ab->mem + mapped);
}

static void
bus_write32(struct ath12k_base *ab, u32 offset, u32 value)
{
	u32 mapped;
	if (bus.quiet || ab->mem == NULL)
		return;
	/*
	 * WCN7750 WPSS static 2 MB BAR0 exposes UMAC (Window 1) and CE (Window 2),
	 * not CMEM. Disable REO/WBM Hardware Cookie Conversion so ath12k uses its
	 * built-in SW cookie conversion (ath12k_dp_get_rx_desc / get_tx_desc)
	 * instead of reading 0xdeaddeaddeaddead from unmapped CMEM.
	 */
	if (offset == 0x00a3806cu) {
		lx_tell("ath12k: disabling HW cookie conversion (dev_mem[0]=%#llx+%#llx, cmem_base=%#x)\n",
			(unsigned long long)ab->qmi.dev_mem[0].start,
			(unsigned long long)ab->qmi.dev_mem[0].size, value);
	} else if (offset == 0x00a38070u) {
		/* Clear only HAL_REO1_SW_COOKIE_CFG_ENABLE (bit 19) & GLOBAL_ENABLE (bit 20) */
		value &= ~((1u << 19) | (1u << 20));
	} else if (offset == 0x00a34090u || offset == 0x00a34094u) {
		/* Preserve firmware defaults in WBM cookie regs; do not enable HW CC */
		return;
	}
	mapped = window_offset(offset);
	if (mapped == 0xffffffffu || mapped + 4 > ab->mem_len) {
		if (!(offset >= 0x100000u && offset < 0x140000u))
			lx_tell("ath12k: bus_write32 out-of-window offset=%#x val=%#x\n", offset, value);
		return;
	}
	*(volatile u32 *)((u8 *)ab->mem + mapped) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
bus_quiet(void)
{
	bus.quiet = true;
	bus.data = false;
	bus.running = false;
}

static void
bus_looks(void *arg)
{
	struct ath12k_base *ab = arg;
	while (bus.running) {
		bus.poll_ticks++;
		for (u32 i = 0; i < ab->hw_params->ce_count; i++) {
			if (!bus.running) break;
			ath12k_ce_per_engine_service(ab, i);
		}
		if (bus.data && ab->dp) {
			for (int i = 0; i < ATH12K_EXT_IRQ_GRP_NUM_MAX; i++) {
				if (!bus.running || !bus.data) break;
				ath12k_dp_service_srng(ab->dp, &ab->ext_irq_grp[i], DATA_BUDGET);
			}
		}
		lx_pause_ms(1);
	}
}

#define MSI_CE_BASE 0
#define MSI_CE_NUM  8
#define MSI_DP_BASE 8
#define MSI_DP_NUM  11
static void bus_get_ce_msi_idx(struct ath12k_base *ab, u32 ce_id, u32 *msi_idx);

static void
irq_ce(void *arg)
{
	struct ath12k_ce_pipe *pipe = arg;
	u32 msi_idx = 0;
	if (!bus.running || bus.quiet)
		return;
	bus.irq_ce_hits++;
	ath12k_ce_per_engine_service(pipe->ab, pipe->pipe_num);
	bus_get_ce_msi_idx(pipe->ab, pipe->pipe_num, &msi_idx);
	if (bus.running && !bus.quiet)
		lx_os_irq_enable(MSI_CE_BASE + msi_idx);
}

static void
irq_group(void *arg)
{
	struct ath12k_ext_irq_grp *group = arg;
	int rounds = 0;
	if (!bus.running || bus.quiet || !bus.data || !group->ab->dp)
		return;
	bus.irq_dp_hits++;
	while (rounds++ < 4) {
		int done = ath12k_dp_service_srng(group->ab->dp, group, DATA_BUDGET);
		if (done < DATA_BUDGET)
			break;
	}
	if (bus.running && !bus.quiet && bus.data)
		lx_os_irq_enable(MSI_DP_BASE + (unsigned)group->grp_id);
}



static int
bus_get_user_msi_vector(struct ath12k_base *ab, char *user_name, int *num_vectors,
    u32 *user_base_data, u32 *base_vector)
{
	(void)ab;
	if (strcmp(user_name, "CE") == 0) {
		*num_vectors = MSI_CE_NUM;
		*user_base_data = bus.msi_base_data + MSI_CE_BASE;
		*base_vector = MSI_CE_BASE;
		return 0;
	}
	if (strcmp(user_name, "DP") == 0) {
		*num_vectors = MSI_DP_NUM;
		*user_base_data = bus.msi_base_data + MSI_DP_BASE;
		*base_vector = MSI_DP_BASE;
		return 0;
	}
	return -EINVAL;
}

static void
bus_get_msi_address(struct ath12k_base *ab, u32 *msi_addr_lo, u32 *msi_addr_hi)
{
	(void)ab;
	*msi_addr_lo = bus.msi_low;
	*msi_addr_hi = bus.msi_high;
}

static void
bus_get_ce_msi_idx(struct ath12k_base *ab, u32 ce_id, u32 *msi_idx)
{
	u32 n = 0;
	for (u32 i = 0; i < ce_id; i++) {
		if (!(ath12k_ce_get_attr_flags(ab, i) & CE_ATTR_DIS_INTR))
			n++;
	}
	*msi_idx = n;
}

static void
irq_attach(struct ath12k_base *ab)
{
	u32 msi_idx = 0;
	bus.ce_irq_count = 0;
	bus.dp_irq_count = 0;
	for (u32 i = 0; i < ab->hw_params->ce_count; i++) {
		if (ath12k_ce_get_attr_flags(ab, i) & CE_ATTR_DIS_INTR)
			continue;
		unsigned vec = MSI_CE_BASE + msi_idx++;
		if (lx_os_irq_attach(vec, irq_ce, &ab->ce.ce_pipe[i]) == 0)
			bus.ce_irqs[bus.ce_irq_count++] = vec;
	}
	for (int i = 0; i < ATH12K_EXT_IRQ_GRP_NUM_MAX; i++) {
		ab->ext_irq_grp[i].ab = ab;
		ab->ext_irq_grp[i].grp_id = i;
		unsigned vec = MSI_DP_BASE + (unsigned)i;
		if (lx_os_irq_attach(vec, irq_group, &ab->ext_irq_grp[i]) == 0)
			bus.dp_irqs[bus.dp_irq_count++] = vec;
	}
}

static int
bus_start(struct ath12k_base *ab)
{
	lx_tell("ath12k: bus_start() entered!\n");
	bus.quiet = false;
	bus.running = true;
	ath12k_ce_rx_post_buf(ab);
	if (bus.use_irq) {
		for (int i = 0; i < bus.ce_irq_count; i++)
			lx_os_irq_enable(bus.ce_irqs[i]);
	} else {
		lx_os_thread("ath12k-poll", bus_looks, ab);
	}
	return 0;
}

static void
bus_stop(struct ath12k_base *ab)
{
	bus.running = false;
	bus.data = false;
	if (bus.use_irq) {
		for (int i = 0; i < bus.ce_irq_count; i++)
			lx_os_irq_disable(bus.ce_irqs[i]);
		for (int i = 0; i < bus.dp_irq_count; i++)
			lx_os_irq_disable(bus.dp_irqs[i]);
	}
	ath12k_ce_cleanup_pipes(ab);
}

static int bus_power_up(struct ath12k_base *ab) { (void)ab; return 0; }
static void bus_power_down(struct ath12k_base *ab, bool is_suspend) { (void)ab; (void)is_suspend; }

static void
bus_irq_enable(struct ath12k_base *ab)
{
	(void)ab;
	bus.data = true;
	if (bus.use_irq) {
		for (int i = 0; i < bus.dp_irq_count; i++)
			lx_os_irq_enable(bus.dp_irqs[i]);
	}
}

static void
bus_irq_disable(struct ath12k_base *ab)
{
	(void)ab;
	bus.data = false;
	if (bus.use_irq) {
		for (int i = 0; i < bus.dp_irq_count; i++)
			lx_os_irq_disable(bus.dp_irqs[i]);
	}
}

static int
bus_map_service_to_pipe(struct ath12k_base *ab, u16 service_id, u8 *ul_pipe, u8 *dl_pipe)
{
	const struct service_to_pipe *entry;
	bool ul_set = false, dl_set = false;
	for (u32 i = 0; i < ab->hw_params->svc_to_ce_map_len; i++) {
		entry = &ab->hw_params->svc_to_ce_map[i];
		if (__le32_to_cpu(entry->service_id) != service_id)
			continue;
		switch (__le32_to_cpu(entry->pipedir)) {
		case PIPEDIR_NONE:
			break;
		case PIPEDIR_IN:
			*dl_pipe = __le32_to_cpu(entry->pipenum);
			dl_set = true;
			break;
		case PIPEDIR_OUT:
			*ul_pipe = __le32_to_cpu(entry->pipenum);
			ul_set = true;
			break;
		case PIPEDIR_INOUT:
			*dl_pipe = __le32_to_cpu(entry->pipenum);
			*ul_pipe = __le32_to_cpu(entry->pipenum);
			dl_set = true;
			ul_set = true;
			break;
		}
	}
	return (ul_set || dl_set) ? 0 : -ENOENT;
}

static const struct ath12k_hif_ops bus_ops = {
	.read32 = bus_read32,
	.write32 = bus_write32,
	.start = bus_start,
	.stop = bus_stop,
	.power_up = bus_power_up,
	.power_down = bus_power_down,
	.irq_enable = bus_irq_enable,
	.irq_disable = bus_irq_disable,
	.map_service_to_pipe = bus_map_service_to_pipe,
	.get_user_msi_vector = bus_get_user_msi_vector,
	.get_msi_address = bus_get_msi_address,
	.get_ce_msi_idx = bus_get_ce_msi_idx,
};

/* ---- QMI interceptors for WCN7750 WPSS ------------------------------------------------------- */

static const struct qmi_elem_info wcn7750_ddr_range_ei[] = {
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY,
	  .tlv_type = 0, .offset = offsetof(struct qmi_wlanfw_host_ddr_range, start) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY,
	  .tlv_type = 0, .offset = offsetof(struct qmi_wlanfw_host_ddr_range, size) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

struct wcn7750_host_cap_req {
	u8 num_clients_valid;
	u32 num_clients;
	u8 bdf_support_valid;
	u8 bdf_support;
	u8 cal_done_valid;
	u8 cal_done;
	u8 ddr_range_valid;
	struct qmi_wlanfw_host_ddr_range ddr_range[3];
	u8 host_build_type_valid;
	u32 host_build_type;
	u8 feature_list_valid;
	u64 feature_list;
	u8 ddr_type_valid;
	u32 ddr_type;
};

static const struct qmi_elem_info wcn7750_host_cap_req_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct wcn7750_host_cap_req, num_clients_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct wcn7750_host_cap_req, num_clients) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x14, .offset = offsetof(struct wcn7750_host_cap_req, bdf_support_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x14, .offset = offsetof(struct wcn7750_host_cap_req, bdf_support) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x1A, .offset = offsetof(struct wcn7750_host_cap_req, cal_done_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x1A, .offset = offsetof(struct wcn7750_host_cap_req, cal_done) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x1F, .offset = offsetof(struct wcn7750_host_cap_req, ddr_range_valid) },
	{ .data_type = QMI_STRUCT, .elem_len = 3,
	  .elem_size = sizeof(struct qmi_wlanfw_host_ddr_range), .array_type = STATIC_ARRAY,
	  .tlv_type = 0x1F, .offset = offsetof(struct wcn7750_host_cap_req, ddr_range),
	  .ei_array = wcn7750_ddr_range_ei },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x20, .offset = offsetof(struct wcn7750_host_cap_req, host_build_type_valid) },
	{ .data_type = QMI_SIGNED_4_BYTE_ENUM, .elem_len = 1, .elem_size = sizeof(u32),
	  .array_type = NO_ARRAY, .tlv_type = 0x20, .offset = offsetof(struct wcn7750_host_cap_req, host_build_type) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x27, .offset = offsetof(struct wcn7750_host_cap_req, feature_list_valid) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY,
	  .tlv_type = 0x27, .offset = offsetof(struct wcn7750_host_cap_req, feature_list) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x2C, .offset = offsetof(struct wcn7750_host_cap_req, ddr_type_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x2C, .offset = offsetof(struct wcn7750_host_cap_req, ddr_type) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

struct wcn7750_qdss_cfg_req {
	u8 total_size_valid;
	u32 total_size;
	u8 seg_id_valid;
	u32 seg_id;
	u8 data_valid;
	u32 data_len;
	u8 data[6144];
	u8 end_valid;
	u8 end;
};

static const struct qmi_elem_info wcn7750_qdss_cfg_req_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct wcn7750_qdss_cfg_req, total_size_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct wcn7750_qdss_cfg_req, total_size) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x11, .offset = offsetof(struct wcn7750_qdss_cfg_req, seg_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x11, .offset = offsetof(struct wcn7750_qdss_cfg_req, seg_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct wcn7750_qdss_cfg_req, data_valid) },
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u16), .array_type = NO_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct wcn7750_qdss_cfg_req, data_len) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 6144, .elem_size = sizeof(u8), .array_type = VAR_LEN_ARRAY,
	  .tlv_type = 0x12, .offset = offsetof(struct wcn7750_qdss_cfg_req, data) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x13, .offset = offsetof(struct wcn7750_qdss_cfg_req, end_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x13, .offset = offsetof(struct wcn7750_qdss_cfg_req, end) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static struct qmi_msg_handler wrapped_handlers[16];
static void (*saved_mem_ready_fn)(struct qmi_handle *, struct sockaddr_qrtr *, struct qmi_txn *, const void *);
static const struct qmi_elem_info empty_ind_ei[] = {
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

int
lx_qmi_handle_init(struct qmi_handle *qmi, size_t max_msg_len, const struct qmi_ops *ops,
    const struct qmi_msg_handler *handlers)
{
	int n = 0;
	const struct qmi_msg_handler *fw_ready = NULL;
	if (handlers) {
		while (handlers[n].msg_id != 0 && n < 14) {
			wrapped_handlers[n] = handlers[n];
			if (wrapped_handlers[n].decoded_size == 0) wrapped_handlers[n].decoded_size = 8;
			if (handlers[n].msg_id == QMI_WLFW_FW_READY_IND_V01)
				fw_ready = &handlers[n];
			if (handlers[n].msg_id == QMI_WLFW_FW_MEM_READY_IND_V01)
				saved_mem_ready_fn = handlers[n].fn;
			n++;
		}
		(void)fw_ready; (void)empty_ind_ei;
		memset(&wrapped_handlers[n], 0, sizeof(wrapped_handlers[n]));
		handlers = wrapped_handlers;
	}
	return qmi_handle_init(qmi, max_msg_len, ops, handlers);
}

int
lx_qmi_add_lookup(struct qmi_handle *qmi, unsigned int service, unsigned int version, unsigned int instance)
{
	lx_tell("ath12k: qmi_add_lookup service=%#x ver=%u inst=%u\n", service, version, instance);
	if (service == ATH12K_QMI_WLFW_SERVICE_ID_V01 && instance != 3) {
		lx_tell("ath12k: redirecting WLFW QMI lookup instance %u -> 3 (WCN7750 WPSS)\n", instance);
		instance = 3;
	}
	return qmi_add_lookup(qmi, service, version, instance);
}

int
lx_qmi_send_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq, struct qmi_txn *txn,
    int msg_id, size_t largest, const struct qmi_elem_info *ei, const void *structure)
{
	if (msg_id == QMI_WLANFW_PHY_CAP_REQ_V01) {
		lx_tell("ath12k: skipping PHY_CAP_REQ (0x%x) on WCN7750 WPSS\n", msg_id);
		return -EOPNOTSUPP;
	}
	if (msg_id == QMI_WLANFW_IND_REGISTER_REQ_V01) {
		struct qmi_wlanfw_ind_register_req_msg_v01 req = *(const struct qmi_wlanfw_ind_register_req_msg_v01 *)structure;
		req.fw_init_done_enable_valid = 1;
		req.fw_init_done_enable = 1;
		lx_tell("ath12k: QMI TX IND_REGISTER (0x20) with fw_init_done_enable=1\n");
		return qmi_send_request(qmi, sq, txn, msg_id, largest, ei, &req);
	}
	if (msg_id == QMI_WLANFW_HOST_CAP_REQ_V01) {
		struct wcn7750_host_cap_req req;
		memset(&req, 0, sizeof(req));
		req.num_clients_valid = 1;
		req.num_clients = 1;
		req.bdf_support_valid = 1;
		req.bdf_support = 1;
		req.cal_done_valid = 1;
		req.cal_done = 0;
		req.ddr_range_valid = 1;
		req.ddr_range[0].start = 0xb0000000ULL;
		req.ddr_range[0].size  = 0x10010000ULL;
		req.ddr_range[1].start = 0xa6400000ULL;
		req.ddr_range[1].size  = 0x00c00000ULL;
		req.host_build_type_valid = 1;
		req.host_build_type = 2; /* SECONDARY */
		req.feature_list_valid = 1;
		req.feature_list = (1ULL << 6); /* CNSS_AUX_UC_SUPPORT_V01 */
		req.ddr_type_valid = 1;
		req.ddr_type = 8; /* LPDDR5 */
		host_cap_sent = true;
		lx_tell("ath12k: QMI TX HOST_CAP (0x34) ddr_range=[0xb0000000+0x10010000, 0xa6400000+0xc00000] feature=%#llx ddr_type=8\n",
		    (unsigned long long)req.feature_list);
		return qmi_send_request(qmi, sq, txn, msg_id, 261, wcn7750_host_cap_req_ei, &req);
	}
	if (msg_id == QMI_WLANFW_AUX_UC_INFO_REQ_V01) {
		mem_ready_seen = true; /* reuse flag to mean aux_uc_sent -> kick QDSS */
		lx_tell("ath12k: QMI TX AUX_UC_INFO (0x5a)\n");
	}
	if (msg_id == QMI_WLANFW_WLAN_CFG_REQ_V01) {
		const struct qmi_wlanfw_wlan_cfg_req_msg_v01 *c = structure;
		lx_tell("ath12k: WLAN_CFG tgt=%u svc=%u sh_v3=%u(%u)\n",
		    c->tgt_cfg_len, c->svc_cfg_len, c->shadow_reg_v3_valid, c->shadow_reg_v3_len);
	}
	if (msg_id == QMI_WLANFW_WLAN_MODE_REQ_V01) {
		const struct qmi_wlanfw_wlan_mode_req_msg_v01 *m = structure;
		lx_tell("ath12k: QMI TX WLAN_MODE (0x22) mode=%u\n", m->mode);
		if (m->mode == ATH12K_FIRMWARE_MODE_OFF)
			bus_quiet();
	} else if (msg_id != QMI_WLANFW_BDF_DOWNLOAD_REQ_V01) {
		lx_tell("ath12k: QMI TX msg=%#x\n", msg_id);
	}
	return qmi_send_request(qmi, sq, txn, msg_id, largest, ei, structure);
}

/* ---- Entry points exported to XNU (bsd/sys/hakios.lx.h) -------------------------------------- */

int
lx_prepare(void)
{
	int err = lx_base_init();
	if (err)
		return err;
	return lx_pool_init();
}

int
lx_start(void)
{
	struct ath12k_base *ab;
	unsigned dbg, irq, do_scan, do_join, stay;
	unsigned long long bar_pa = BAR0_PA_DEFAULT;
	unsigned long bar_size = BAR0_SIZE_DEFAULT;
	unsigned long long msi_addr = 0;
	int ret;

	ret = lx_prepare();
	if (ret)
		return ret;

	memset(&bus, 0, sizeof(bus));
	memset(&radio_dev, 0, sizeof(radio_dev));
	(void)0;
	stayed_up = false;
	host_cap_sent = false;
	mem_ready_seen = false;

	dbg = lx_os_option("wifi_debug");
	irq = lx_os_option("wifi_irq");
	do_scan = lx_os_option("wifi_scan");
	do_join = lx_os_option("wifi_join");
	stay = lx_os_option("wifi");
	ath12k_debug_mask = dbg;
	bus.use_irq = (irq != 0);

	if (lx_os_irq_msi(&msi_addr, &bus.msi_base_data)) {
		bus.msi_low = (u32)(msi_addr & 0xffffffffULL);
		bus.msi_high = (u32)(msi_addr >> 32);
	} else {
		bus.msi_low = 0x17110040U;
		bus.msi_high = 0;
		bus.msi_base_data = 0;
	}

	ab = ath12k_core_alloc(&radio_dev, 0, ATH12K_BUS_AHB);
	if (!ab) {
		lx_tell("ath12k: ath12k_core_alloc failed\n");
		return -ENOMEM;
	}
	bus.ab = ab;
	driver = ab;

	ab->hw_rev = ATH12K_HW_QCC2072_HW10;
	ab->target_mem_mode = ATH12K_QMI_MEMORY_MODE_DEFAULT;
	ab->hif.ops = &bus_ops;
	ab->static_window_map = true;
	ab->mem = lx_os_map_registers(bar_pa, bar_size);
	ab->mem_len = bar_size;
	if (!ab->mem) {
		lx_tell("ath12k: failed to map BAR0 %#llx (%#lx)\n", bar_pa, bar_size);
		ath12k_core_free(ab);
		driver = NULL;
		return -ENOMEM;
	}

	if ((ret = ath12k_wifi7_hw_init(ab)) != 0) {
		lx_tell("ath12k: hw_init failed: %d\n", ret);
		goto err_free;
	}
	{
		static struct ath12k_hw_params wcn7750_hw_params;
		wcn7750_hw_params = *ab->hw_params;
		wcn7750_hw_params.idle_ps = false;
		wcn7750_hw_params.supports_sta_ps = false;
		wcn7750_hw_params.supports_suspend = false;
		wcn7750_hw_params.supports_aspm = false;
		ab->hw_params = &wcn7750_hw_params;
	}
	ab->qmi.ce_cfg.tgt_ce = ab->hw_params->target_ce_config;
	ab->qmi.ce_cfg.tgt_ce_len = ab->hw_params->target_ce_count;
	ab->qmi.ce_cfg.svc_to_ce_map = ab->hw_params->svc_to_ce_map;
	ab->qmi.ce_cfg.svc_to_ce_map_len = ab->hw_params->svc_to_ce_map_len;
	if ((ret = ath12k_core_pre_init(ab)) != 0 ||
	    (ret = ath12k_hal_srng_init(ab)) != 0 ||
	    (ret = ath12k_ce_alloc_pipes(ab)) != 0) {
		lx_tell("ath12k: early init failed: %d\n", ret);
		goto err_free;
	}
	if (bus.use_irq)
		irq_attach(ab);
	if ((ab->dp = ath12k_wifi7_dp_device_alloc(ab)) == NULL) { ret = -ENOMEM;
		lx_tell("ath12k: ath12k_wifi7_arch_init failed: %d\n", ret);
		goto err_ce;
	}

	lx_tell("ath12k: starting WCN7750/QCC2072 core init (BAR0=%#llx, irq=%d, msi=%#x)\n",
	    bar_pa, bus.use_irq, bus.msi_low);
	if ((ret = ath12k_core_init(ab)) != 0) {
		lx_tell("ath12k: ath12k_core_init failed: %d\n", ret);
		goto err_arch;
	}

	/* Wait up to 15 s for QMI + HTC + WMI + mac80211 registration */
	bool cap_kicked = false;
	for (int ms = 0; ms < 15000; ms += 50) {
		if (test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags))
			break;
		if (host_cap_sent && !cap_kicked) {
			lx_pause_ms(100);
			cap_kicked = true;
			struct qmi_txn ktxn;
			static struct qmi_wlanfw_cap_req_msg_v01 kreq;
			static struct qmi_wlanfw_cap_resp_msg_v01 kresp;
			memset(&kreq, 0, sizeof(kreq));
			memset(&kresp, 0, sizeof(kresp));
			static const struct qmi_elem_info kreq_ei[] = { { .data_type = QMI_EOTI } };
			static const struct qmi_elem_info kresp_ei[] = {
				{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01),
				  .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = 0, .ei_array = qmi_response_type_v01_ei },
				{ .data_type = QMI_EOTI },
			};
			if (qmi_txn_init(&ab->qmi.handle, &ktxn, kresp_ei, &kresp) >= 0) {
				lx_tell("ath12k: sending WPSS CAP_REQ (0x24) kick to trigger FW_MEM_READY (0x37)\n");
				if (qmi_send_request(&ab->qmi.handle, NULL, &ktxn, QMI_WLANFW_CAP_REQ_V01, 0, kreq_ei, &kreq) == 0) {
					int w = qmi_txn_wait(&ktxn, msecs_to_jiffies(3000));
					lx_tell("ath12k: WPSS CAP_REQ (0x24) reply=%d result=%u err=%u\n", w, kresp.resp.result, kresp.resp.error);
					if (w >= 0 && kresp.resp.result == 0 && saved_mem_ready_fn) {
						lx_tell("ath12k: posting synthetic FW_MEM_READY to start BDF/M3/aux_ucode load\n");
						saved_mem_ready_fn(&ab->qmi.handle, NULL, NULL, NULL);
					}
				} else {
					qmi_txn_cancel(&ktxn);
				}
			}
		}
		if (mem_ready_seen) {
			mem_ready_seen = false;
			lx_pause_ms(50);
			const void *qdata = NULL;
			unsigned long qsize = 0;
			if (lx_os_firmware("qdss_trace_config_perf_v1.cfg", &qdata, &qsize) == 0 && qdata && qsize > 0 && qsize <= 6144) {
				static struct wcn7750_qdss_cfg_req qreq;
				struct qmi_response_type_v01 qresp;
				struct qmi_txn qtxn;
				static const struct qmi_elem_info qresp_ei[] = {
					{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01),
					  .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = 0, .ei_array = qmi_response_type_v01_ei },
					{ .data_type = QMI_EOTI },
				};
				memset(&qreq, 0, sizeof(qreq));
				memset(&qresp, 0, sizeof(qresp));
				qreq.total_size_valid = 1; qreq.total_size = (u32)qsize;
				qreq.seg_id_valid = 1; qreq.seg_id = 0;
				qreq.data_valid = 1; qreq.data_len = (u32)qsize;
				memcpy(qreq.data, qdata, qsize);
				qreq.end_valid = 1; qreq.end = 1;
				if (qmi_txn_init(&ab->qmi.handle, &qtxn, qresp_ei, &qresp) >= 0) {
					lx_tell("ath12k: sending QDSS trace config (0x44, %lu bytes)\n", qsize);
					if (qmi_send_request(&ab->qmi.handle, NULL, &qtxn, 0x0044, 6167, wcn7750_qdss_cfg_req_ei, &qreq) == 0) {
						int w = qmi_txn_wait(&qtxn, msecs_to_jiffies(3000));
						lx_tell("ath12k: QDSS (0x44) reply=%d result=%u err=%u\n", w, qresp.result, qresp.error);
					} else {
						qmi_txn_cancel(&qtxn);
					}
				}
			}
		}
		lx_pause_ms(50);
	}
	if (!test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags)) {
		lx_tell("ath12k: radio did not reach REGISTERED within 15 s (flags=%#lx)\n", ab->dev_flags);
		ret = -ETIMEDOUT;
		goto err_deinit;
	}
	lx_tell("ath12k: WCN7750 RADIO REGISTERED WITH MAC80211!\n");

	if (do_scan) {
		ret = lx_station_scan();
		lx_tell("ath12k: scan result: %d\n", ret);
	}
	if (do_join) {
		ret = lx_station_join();
		lx_tell("ath12k: join result: %d\n", ret);
		if (ret == 0) {
			stayed_up = true;
			return 0;
		}
	}
	if ((stay || lx_os_option("wifi_station")) && !do_join) {
		ret = lx_station_offer();
		lx_tell("ath12k: station offered to iOS: %d\n", ret);
		if (ret == 0) {
			stayed_up = true;
			return 0;
		}
	}

err_deinit:
	if (bus.use_irq)
		lx_tell("ath12k: irq stats: ce=%lu dp=%lu\n", bus.irq_ce_hits, bus.irq_dp_hits);
	if (test_bit(ATH12K_FLAG_REGISTERED, &ab->dev_flags)) {
		if (ab->ag)
			ath12k_core_hw_group_cleanup(ab->ag);
		ath12k_core_deinit(ab);
	}
	bus_quiet();
	if (bus.use_irq)
		lx_os_irq_detach_all();
err_arch:
	if (ab->dp) { ath12k_wifi7_dp_device_free(ab->dp); ab->dp = NULL; }
err_ce:
	ath12k_ce_free_pipes(ab);
	ath12k_hal_srng_deinit(ab);
err_free:
	ath12k_core_free(ab);
	driver = NULL;
	return ret;
}

void
lx_stop(void)
{
	struct ath12k_base *ab = driver;
	driver = NULL;
	if (!ab)
		return;
	if (stayed_up) {
		lx_station_withdraw();
		lx_station_leave();
		stayed_up = false;
	}
	bus_quiet();
	if (bus.use_irq)
		lx_os_irq_detach_all();
	set_bit(ATH12K_FLAG_UNREGISTERING, &ab->dev_flags);
	if (ab->ag)
		ath12k_core_hw_group_cleanup(ab->ag);
	ath12k_core_deinit(ab);
	if (ab->dp) { ath12k_wifi7_dp_device_free(ab->dp); ab->dp = NULL; }
	/* Avoid double-free on CE pipe rings already torn down during shutdown/return-to-loader. */
}

int
lx_transmit(const unsigned char *frame, unsigned long length)
{
	return lx_station_send(frame, length);
}
