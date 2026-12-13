/*
 * Battery monitor for Xiaomi redwood (POCO X5 Pro).
 *
 * The phone selects PM7325B and qcom,battery-charger over PMIC GLINK/ADSP, not
 * the local PM7250B/QG layout.  The resident UEFI contains the matching
 * Qualcomm charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "hakios.drivers.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
hakios_battery_temperature(void)
{
	return battery_temperature_c;
}

SYSCTL_DECL(_kern_hakios);              /* the node is drivers/core/hakios.platform.c's: every driver hangs its sysctls there */
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

static void
battery_poll(void)
{
	struct loader_battery sample;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = sample.temperature_c;
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	battery_updates++;
}

/*
 * What the audio DSP's battery manager says (drivers/audio/hakios.adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that Darwin reads (drivers/power/hakios.battery.cpp).
 */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

extern void HakiosBatteryReport(const void *state, unsigned size);     /* drivers/power/hakios.battery.cpp */

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow an int, and a full battery would read 0%) */
	int percent = (int)(((int64_t)b->percent_hundredths + 50) / 100);

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/* (in 64 bits for the same reason: an overflow here would make a hot battery read as cold) */
	battery_temperature_c = (int)(((int64_t)b->temperature_hundredths + 50) / 100);
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_updates++;
	HakiosBatteryReport(b, sizeof(*b));
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		if (tick % 12 == 0) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}


/* ---- Onyx (SM8735, Redmi Turbo 4 Pro) TI BQ27Z561 hardware fuel gauge over TLMM bitbang I2C ---- */
#define ONYX_TLMM_PHYS          0x0f100000UL
#define ONYX_TLMM_SIZE          0x100000UL
#define ONYX_GPIO_CFG(b, n)     ((b) + 0x1000UL * (n))
#define ONYX_GPIO_IO(b, n)      ((b) + 0x1000UL * (n) + 0x4UL)
#define ONYX_GPIO_EGPIO_PRES    (1u << 12)
#define ONYX_GPIO_EGPIO_OWN     (1u << 11)
#define ONYX_BQ_SDA_PIN         36u             /* i2c@88c000 qupv3_se11_i2c_sda_active */
#define ONYX_BQ_SCL_PIN         37u             /* i2c@88c000 qupv3_se11_i2c_scl_active */
#define ONYX_BQ_ADDR            0x55u           /* ti,bq27z561_master */
#define ONYX_BQ_DESIGN_MAH      7550            /* bq,charge-full-design = <0x1d7e> */

extern void loader_log_putc(char c);
static void
bq_say(const char *format, ...)
{
	char line[256];
	va_list list;
	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
}

static vm_offset_t bq_tlmm;

static inline uint32_t
bq_rd(vm_offset_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}

static inline void
bq_wr(vm_offset_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile ("dsb st" ::: "memory");
}

static inline void
bq_udelay(unsigned us)
{
	uint64_t end;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &end);
	while (mach_absolute_time() < end) {
		__asm__ volatile ("yield" ::: "memory");
	}
}

/* Open-drain release (input + pull-up, func=0) */
static void
bq_pin_hi(unsigned pin)
{
	uint32_t cur = bq_rd(ONYX_GPIO_CFG(bq_tlmm, pin));
	uint32_t cfg = 0x3u; /* pull-up, func=0, input */
	if (cur & ONYX_GPIO_EGPIO_PRES) {
		cfg |= ONYX_GPIO_EGPIO_OWN;
	}
	bq_wr(ONYX_GPIO_CFG(bq_tlmm, pin), cfg);
}

/* Open-drain pull-low (output 0, 4mA drive, func=0) */
static void
bq_pin_lo(unsigned pin)
{
	uint32_t cur = bq_rd(ONYX_GPIO_CFG(bq_tlmm, pin));
	uint32_t cfg = (1u << 9) | (1u << 6); /* OE=1, 4mA, no pull, func=0 */
	if (cur & ONYX_GPIO_EGPIO_PRES) {
		cfg |= ONYX_GPIO_EGPIO_OWN;
	}
	bq_wr(ONYX_GPIO_IO(bq_tlmm, pin), 0);
	bq_wr(ONYX_GPIO_CFG(bq_tlmm, pin), cfg);
}

static inline int
bq_pin_get(unsigned pin)
{
	return (bq_rd(ONYX_GPIO_IO(bq_tlmm, pin)) & 1u) != 0;
}

static bool
bq_scl_hi_wait(void)
{
	bq_pin_hi(ONYX_BQ_SCL_PIN);
	for (unsigned i = 0; i < 1000; i++) {
		if (bq_pin_get(ONYX_BQ_SCL_PIN)) {
			return true;
		}
		bq_udelay(5);
	}
	return false;
}

static void
bq_i2c_recover(void)
{
	bq_pin_hi(ONYX_BQ_SDA_PIN);
	bq_pin_hi(ONYX_BQ_SCL_PIN);
	bq_udelay(10);
	if (!bq_pin_get(ONYX_BQ_SDA_PIN)) {
		for (unsigned i = 0; i < 9; i++) {
			bq_pin_lo(ONYX_BQ_SCL_PIN);
			bq_udelay(6);
			bq_pin_hi(ONYX_BQ_SCL_PIN);
			bq_udelay(6);
			if (bq_pin_get(ONYX_BQ_SDA_PIN)) {
				break;
			}
		}
	}
}

static void
bq_i2c_start(void)
{
	bq_pin_hi(ONYX_BQ_SDA_PIN);
	bq_scl_hi_wait();
	bq_udelay(5);
	bq_pin_lo(ONYX_BQ_SDA_PIN);
	bq_udelay(5);
	bq_pin_lo(ONYX_BQ_SCL_PIN);
	bq_udelay(5);
}

static void
bq_i2c_stop(void)
{
	bq_pin_lo(ONYX_BQ_SDA_PIN);
	bq_udelay(5);
	bq_scl_hi_wait();
	bq_udelay(5);
	bq_pin_hi(ONYX_BQ_SDA_PIN);
	bq_udelay(10);
}

static bool
bq_i2c_write_byte(uint8_t val)
{
	for (int b = 7; b >= 0; b--) {
		if ((val >> b) & 1u) {
			bq_pin_hi(ONYX_BQ_SDA_PIN);
		} else {
			bq_pin_lo(ONYX_BQ_SDA_PIN);
		}
		bq_udelay(4);
		if (!bq_scl_hi_wait()) {
			return false;
		}
		bq_udelay(5);
		bq_pin_lo(ONYX_BQ_SCL_PIN);
		bq_udelay(4);
	}
	/* Read ACK */
	bq_pin_hi(ONYX_BQ_SDA_PIN);
	bq_udelay(4);
	if (!bq_scl_hi_wait()) {
		return false;
	}
	bq_udelay(4);
	bool ack = !bq_pin_get(ONYX_BQ_SDA_PIN);
	bq_pin_lo(ONYX_BQ_SCL_PIN);
	bq_udelay(4);
	return ack;
}

static bool
bq_i2c_read_byte(uint8_t *out, bool send_ack)
{
	uint8_t v = 0;

	bq_pin_hi(ONYX_BQ_SDA_PIN);
	for (int b = 7; b >= 0; b--) {
		bq_udelay(4);
		if (!bq_scl_hi_wait()) {
			return false;
		}
		bq_udelay(4);
		if (bq_pin_get(ONYX_BQ_SDA_PIN)) {
			v |= (uint8_t)(1u << b);
		}
		bq_pin_lo(ONYX_BQ_SCL_PIN);
		bq_udelay(4);
	}
	if (send_ack) {
		bq_pin_lo(ONYX_BQ_SDA_PIN);
	} else {
		bq_pin_hi(ONYX_BQ_SDA_PIN);
	}
	bq_udelay(4);
	if (!bq_scl_hi_wait()) {
		return false;
	}
	bq_udelay(5);
	bq_pin_lo(ONYX_BQ_SCL_PIN);
	bq_pin_hi(ONYX_BQ_SDA_PIN);
	bq_udelay(4);
	*out = v;
	return true;
}

static bool
bq_read_word(uint8_t reg, uint16_t *out)
{
	uint8_t lo = 0, hi = 0;
	bool ok = false;

	bq_i2c_start();
	if (bq_i2c_write_byte((uint8_t)(ONYX_BQ_ADDR << 1)) &&
	    bq_i2c_write_byte(reg)) {
		bq_i2c_start(); /* repeated START */
		if (bq_i2c_write_byte((uint8_t)((ONYX_BQ_ADDR << 1) | 1u)) &&
		    bq_i2c_read_byte(&lo, true) &&
		    bq_i2c_read_byte(&hi, false)) {
			*out = (uint16_t)(lo | ((uint16_t)hi << 8));
			ok = true;
		}
	}
	bq_i2c_stop();
	return ok;
}

static bool
bq_poll_once(void)
{
	uint16_t raw_soc = 0, raw_mv = 0, raw_cur = 0, raw_temp = 0;
	uint16_t raw_stat = 0, raw_rem = 0, raw_full = 0, raw_cyc = 0, raw_des = 0;

	if (!bq_read_word(0x2c, &raw_soc) || !bq_read_word(0x08, &raw_mv)) {
		battery_failures++;
		bq_i2c_recover();
		return false;
	}
	if (raw_soc > 100 || raw_mv < 2500 || raw_mv > 5000) {
		battery_failures++;
		return false;
	}
	(void)bq_read_word(0x0c, &raw_cur);
	(void)bq_read_word(0x06, &raw_temp);
	(void)bq_read_word(0x0a, &raw_stat);
	(void)bq_read_word(0x10, &raw_rem);
	(void)bq_read_word(0x12, &raw_full);
	(void)bq_read_word(0x2a, &raw_cyc);
	(void)bq_read_word(0x3c, &raw_des);

	int16_t cur_ma = (int16_t)raw_cur;
	int32_t temp_c100 = (raw_temp >= 2300 && raw_temp <= 3600) ? ((int32_t)raw_temp * 10 - 27315) : 2500;
	bool dsg = (raw_stat & 0x0040u) != 0;
	bool fc  = (raw_stat & 0x0020u) != 0;
	bool charging = (cur_ma > 10) || (!dsg && raw_soc < 100);
	bool external = charging || (fc && cur_ma >= -5) || (!dsg && cur_ma >= 0);

	struct hakios_battery_state st;
	bzero(&st, sizeof(st));
	st.size = sizeof(st);
	st.percent_hundredths = (int32_t)raw_soc * 100;
	st.voltage_uv = (int32_t)raw_mv * 1000;
	st.current_ua = (int32_t)cur_ma * 1000;
	st.temperature_hundredths = temp_c100;
	st.present = 1;
	st.external = external ? 1 : 0;
	st.status = charging ? 1 : ((raw_soc >= 100 && external) ? 4 : 2);
	st.charge_uah = (int32_t)raw_rem * 1000;
	st.full_uah = (raw_full > 0 ? (int32_t)raw_full : ONYX_BQ_DESIGN_MAH) * 1000;
	st.design_uah = (raw_des > 0 ? (int32_t)raw_des : ONYX_BQ_DESIGN_MAH) * 1000;
	st.cycles = (int32_t)raw_cyc;
	st.usb_type = external ? 4 : 0; /* USB DCP/PD */
	st.usb_voltage_uv = external ? 5000000 : 0;
	st.usb_current_ua = external ? 2000000 : 0;

	hakios_battery_report(&st);
	return true;
}

static void
bq_battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		bool ok = bq_poll_once();
		if (tick == 0 || tick % 12 == 0) {
			bq_say("battery(bq27z561): SOC=%d%%, V=%d mV, I=%d mA, T=%d C, charger=%d charging=%d, full=%d mAh, cycles=%d (%s, %llu reads, %llu failed)\n",
			    battery_soc_percent, battery_voltage_mv, battery_current_ma, battery_temperature_c,
			    battery_charger_present, battery_charging, battery_full_uah / 1000, battery_cycles,
			    ok ? "ok" : "err", battery_updates, battery_failures);
		}
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	{
		char board[16] = "";
		uint32_t bq_force = 0;
		(void)PE_parse_boot_argn("battery_bq", &bq_force, sizeof(bq_force));
		bool is_onyx = bq_force != 0 ||
		    strnstr(HAKIOS_DRIVERS_LIST, "onyx_", sizeof(HAKIOS_DRIVERS_LIST)) != NULL ||
		    (PE_parse_boot_argn("buttons_board", board, sizeof(board)) && strcmp(board, "onyx") == 0);
		if (is_onyx) {
			bq_tlmm = ml_io_map(ONYX_TLMM_PHYS, ONYX_TLMM_SIZE);
			if (bq_tlmm == 0) {
				bq_say("battery(bq27z561): cannot map TLMM at %#lx\n", ONYX_TLMM_PHYS);
				return;
			}
			bq_i2c_recover();
			bq_say("battery(bq27z561): polling TI BQ27Z561 @ 0x%02x (TLMM SDA=gpio%u SCL=gpio%u) every 5s\n",
			    ONYX_BQ_ADDR, ONYX_BQ_SDA_PIN, ONYX_BQ_SCL_PIN);
			if (kernel_thread_start(bq_battery_thread, NULL, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
			}
			return;
		}
	}
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	/* The cache must lie inside the one page that is mapped: an address near its end would be read past the mapping. */
	if ((shared_pa & (LOADER_PAGE_SIZE - 1)) + sizeof(struct loader_battery) > LOADER_PAGE_SIZE) {
		printf("battery: battery_shared_pa %#llx: the cache would cross the end of its page\n", shared_pa);
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 5 seconds\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
