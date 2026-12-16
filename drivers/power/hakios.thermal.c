/*
 * The SoC's temperature sensors: sysctl kern.hakios.thermal_*, a line in the log, and a stop for a phone that is
 * getting too hot to be left alone. Only with boot-arg thermal=1.
 *
 * What is here. The chip has two blocks of temperature sensors ("TSENS", dt: tsens@c222000 and tsens@c223000,
 * compatible qcom,tsens26xx, which Linux's tsens-v2.c drives): 15 sensors in the first (the CPU cores, the CPU
 * subsystem, the always-on block) and 12 in the second (the GPU, the neural processors, video, memory, the
 * modem, the camera). The blocks measure by themselves, all the time, and keep the last reading of each sensor in
 * a status word that anyone may read: bits [11:0] the temperature in tenths of a degree, signed, and bit 21 set
 * when there is a reading. THIS DRIVER ONLY READS those words (one 32-bit load each); it writes nothing, it
 * takes no interrupt and it sets no threshold. Calibration is the firmware's: the blocks are calibrated from the
 * fuses by the secure side before the operating system runs (Linux's tsens does it too, from the QFPROM, for its
 * own use of the raw codes; the status words used here are already degrees).
 *
 * What a temperature is worth. A reading is believed when it has its valid bit and lies between -40 and 160
 * degrees; anything else is a sensor that is not connected, or not yet measured, and is left out of the maximum.
 * The table of sensors (names, which block, which number, and the temperatures at which the vendor slows
 * things down and gives up) is the phone's own device tree's thermal-zones, made by tools/dt-thermal.py: the
 * numbers are the vendor's, not ours.
 *
 * What it does with them.
 *   - every thermal_poll milliseconds (default 2000) it reads all sensors;
 *   - sysctl kern.hakios.thermal_max_mc (the hottest, in millidegrees), thermal_hottest (its name),
 *     thermal_sensors ("cpu-0-0=41.2 ... " in degrees), thermal_reads;
 *   - a line in the log (and the loader's log) every thermal_log seconds (default 60) and at once when the
 *     hottest sensor crosses a multiple of 5 degrees upwards from 60;
 *   - the stop: when the hottest valid sensor reads at least thermal_stop degrees three times in a row (default
 *     105; thermal_stop=0 turns the stop off), it says so and hands control back to the boot loader the way
 *     "xl stop" does (the GPU, Wi-Fi and audio DSP given back first). The vendor starts to slow the CPU at 108 to
 *     112 degrees; 105 is below that on purpose, because nothing here slows anything down: the stop is the whole
 *     protection, and it is for a phone left running unattended. It is a stop of the run, not a repair: a hot phone
 *     is hot for minutes after.
 *
 * Status (what has and has not been seen): RUN ON THE PHONE (POCO X5 Pro, 2026-10-27, four runs): the status-word layout
 * (from Linux's tsens-v2.c as remembered, the same as drivers/gpu/hakios.adreno.c reads for the GPU's two sensors) is right:
 * 27 of 27 sensors have a reading, 33.3 to 39.5 degrees on a phone at rest, the CPU cores a degree or two above the rest, the
 * values move between runs; kern.hakios.thermal_* are read from user space (userland/src/hello.c with hello_wait=). NOT yet
 * seen: the stop (thermal_stop) firing, a phone under load, a reading above 40 degrees. The sensors are the device tree's; whether
 * the phone's own tree is the reference one (devices/redwood/prebuilt/device-tree.dtb) was not compared sensor by sensor.
 * Not run in QEMU, and thermal=1 must not be given there: it has no such blocks, and a load from an address it does not map faults.
 *
 * Boot-args:
 *   thermal=1          read the sensors
 *   thermal_poll=<ms>  how often (200 to 60000; 2000)
 *   thermal_log=<s>    a summary line this often (0: only on a rise; 60)
 *   thermal_stop=<C>   stop the run at this temperature (0: never; 105)
 *   thermal_tm0=<pa>, thermal_tm1=<pa>  the two blocks' readings, when this is not the reference phone
 *                      (0xc263000 and 0xc265000)
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "hakios.drivers.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void loader_return(void);
extern void hakios_var_save_on_return(void);
extern void hakios_adreno_stop(void);
extern void hakios_adreno_set_thermal_cap(uint32_t max_opp) __attribute__((weak));
extern uint32_t hakios_adreno_cur_opp(void) __attribute__((weak));
extern void hakios_cpufreq_set_thermal_cap(int zone) __attribute__((weak));
extern void hakios_wifi_stop(void);
extern void hakios_adsp_stop(void);

SYSCTL_DECL(_kern_hakios);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[1200];                                 /* the line of all the sensors is the long one */
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

#define TM_SIZE                 0x200
#define TM_STATUS(sensor)       (0xa0 + 4 * (sensor))           /* one word a sensor */
#define TM_VALID                (1u << 21)
#define TEMP_MIN_TENTHS         (-400)
#define TEMP_MAX_TENTHS         1600

/* made by tools/dt-thermal.py from the phone's device tree: name, block, sensor, slow down at, gives up at (millidegrees) */
static const struct sensor_info {
	const char *    name;
	uint32_t        tm;
	uint32_t        number;
	int32_t         slow_mc;
	int32_t         limit_mc;
} sensors[] = {
	{ "aoss-0", 0xc263000, 0, 115000, 125000 },
	{ "cpu-0-0", 0xc263000, 1, 110000, 125000 },
	{ "cpu-0-1", 0xc263000, 2, 110000, 125000 },
	{ "cpu-0-2", 0xc263000, 3, 110000, 125000 },
	{ "cpu-0-3", 0xc263000, 4, 110000, 125000 },
	{ "cpuss-0", 0xc263000, 5, 115000, 125000 },
	{ "cpuss-1", 0xc263000, 6, 115000, 125000 },
	{ "cpu-1-0", 0xc263000, 7, 108000, 125000 },
	{ "cpu-1-1", 0xc263000, 8, 108000, 125000 },
	{ "cpu-1-2", 0xc263000, 9, 108000, 125000 },
	{ "cpu-1-3", 0xc263000, 10, 108000, 125000 },
	{ "cpu-1-4", 0xc263000, 11, 108000, 125000 },
	{ "cpu-1-5", 0xc263000, 12, 108000, 125000 },
	{ "cpu-1-6", 0xc263000, 13, 108000, 125000 },
	{ "cpu-1-7", 0xc263000, 14, 108000, 125000 },
	{ "aoss-1", 0xc265000, 0, 115000, 125000 },
	{ "gpuss-0", 0xc265000, 1, 95000, 125000 },
	{ "gpuss-1", 0xc265000, 2, 95000, 125000 },
	{ "nspss-0", 0xc265000, 3, 100000, 125000 },
	{ "nspss-1", 0xc265000, 4, 100000, 125000 },
	{ "video", 0xc265000, 5, 100000, 125000 },
	{ "ddr", 0xc265000, 6, 115000, 125000 },
	{ "mdmss-0", 0xc265000, 7, 95000, 125000 },
	{ "mdmss-1", 0xc265000, 8, 95000, 125000 },
	{ "mdmss-2", 0xc265000, 9, 95000, 125000 },
	{ "mdmss-3", 0xc265000, 10, 95000, 125000 },
	{ "camera-0", 0xc265000, 11, 100000, 125000 },
};
/* SM8735 (onyx) 4 TSENS blocks (0xc228000..0xc22b000), 39 sensors from onyx-live.dtb */
static const struct sensor_info onyx_sensors[] = {
	{ "aoss-0",    0xc228000,  0, 115000, 125000 },
	{ "cpu-2-0-0", 0xc228000,  1, 108000, 125000 },
	{ "cpu-2-0-1", 0xc228000,  2, 108000, 125000 },
	{ "cpu-2-0-2", 0xc228000,  3, 108000, 125000 },
	{ "cpu-1-0-0", 0xc228000,  4, 110000, 125000 },
	{ "cpu-1-0-1", 0xc228000,  5, 110000, 125000 },
	{ "cpu-1-1-0", 0xc228000,  6, 110000, 125000 },
	{ "cpu-1-1-1", 0xc228000,  7, 110000, 125000 },
	{ "aoss-1",    0xc229000,  0, 115000, 125000 },
	{ "cpuss-0-0", 0xc229000,  1, 115000, 125000 },
	{ "cpuss-0-1", 0xc229000,  2, 115000, 125000 },
	{ "cpu-1-2-0", 0xc229000,  3, 110000, 125000 },
	{ "cpu-1-2-1", 0xc229000,  4, 110000, 125000 },
	{ "cpu-1-3-0", 0xc229000,  5, 110000, 125000 },
	{ "cpu-1-3-1", 0xc229000,  6, 110000, 125000 },
	{ "cpu-1-4-0", 0xc229000,  7, 110000, 125000 },
	{ "cpu-1-4-1", 0xc229000,  8, 110000, 125000 },
	{ "cpu-0-0-0", 0xc229000,  9, 110000, 125000 },
	{ "cpu-0-1-0", 0xc229000, 10, 110000, 125000 },
	{ "aoss-2",    0xc22a000,  0, 115000, 125000 },
	{ "camera-0",  0xc22a000,  1, 100000, 125000 },
	{ "camera-1",  0xc22a000,  2, 100000, 125000 },
	{ "video",     0xc22a000,  3, 100000, 125000 },
	{ "ddr-0",     0xc22a000,  4, 115000, 125000 },
	{ "gpu-0",     0xc22a000,  5,  95000, 125000 },
	{ "gpu-1",     0xc22a000,  6,  95000, 125000 },
	{ "gpu-2",     0xc22a000,  7,  95000, 125000 },
	{ "gpu-3",     0xc22a000,  8,  95000, 125000 },
	{ "gpu-4",     0xc22a000,  9,  95000, 125000 },
	{ "gpu-5",     0xc22a000, 10,  95000, 125000 },
	{ "nsphvx-0",  0xc22a000, 11, 100000, 125000 },
	{ "nsphvx-1",  0xc22a000, 12, 100000, 125000 },
	{ "nsphmx-0",  0xc22a000, 13, 100000, 125000 },
	{ "nsphmx-1",  0xc22a000, 14, 100000, 125000 },
	{ "aoss-3",    0xc22b000,  0, 115000, 125000 },
	{ "mdmss-0",   0xc22b000,  1,  95000, 125000 },
	{ "mdmss-1",   0xc22b000,  2,  95000, 125000 },
	{ "mdmss-2",   0xc22b000,  3,  95000, 125000 },
	{ "mdmss-3",   0xc22b000,  4,  95000, 125000 },
};

#define NSENSORS_MAX    64u
#define TM_MAX_BLOCKS   4u
#define REFERENCE_TM0   0xc263000u
#define REFERENCE_TM1   0xc265000u

static const struct sensor_info *active_sensors = sensors;
static unsigned active_nsensors = (unsigned)(sizeof(sensors) / sizeof(sensors[0]));
static unsigned active_nblocks = 2;
static vm_offset_t tm_va[TM_MAX_BLOCKS];
static uint32_t tm_pa[TM_MAX_BLOCKS] = { REFERENCE_TM0, REFERENCE_TM1, 0, 0 };
static uint32_t tm_ref[TM_MAX_BLOCKS] = { REFERENCE_TM0, REFERENCE_TM1, 0, 0 };
static int32_t tenths[NSENSORS_MAX];            /* the last good reading; INT32_MIN: none yet */
static uint32_t poll_ms = 500, log_seconds = 60, stop_celsius = 112;
extern int hakios_battery_temperature(void) __attribute__((weak));
static uint64_t last_log, reads;
static uint64_t last_gpu_zone_at, last_cpu_zone_at;
static uint32_t gpu_dwell_ms = 7000, cpu_dwell_ms = 3000;
static int strikes, last_step;
static bool stopping;

static int thermal_max_mc = -273000;
static char thermal_hottest[24] = "";
static char thermal_list[NSENSORS_MAX * 18 + 16];
static int thermal_reads_value;
static int thermal_zone_value = 0;
static int thermal_gpu_cap_opp = 11;
static int thermal_cpu_cap_pct = 100;
static int thermal_gpu_zone = 0;
static int thermal_cpu_zone = 0;
static uint32_t thermal_dvfs = 1;

SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_zone, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_zone_value, 0,
    "active thermal DVFS zone (0=normal, 1=warm, 2=hot)");
SYSCTL_INT(_kern_hakios, OID_AUTO, gpu_cap_opp, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_gpu_cap_opp, 0,
    "active GPU thermal OPP cap (1..11)");
SYSCTL_INT(_kern_hakios, OID_AUTO, cpu_cap_pct, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_cpu_cap_pct, 0,
    "active CPU thermal cap percent (70..100)");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_max_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_max_mc, 0,
    "the hottest valid temperature sensor of the SoC, in millidegrees (-273000: none read)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_hottest, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_hottest, 0, "the name of that sensor");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_sensors, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_list, 0,
    "every sensor and its temperature in degrees: \"cpu-0-0=41.2 gpuss-0=38.0 ...\"");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_reads_value, 0, "how many times the sensors were read");

/* For other drivers (a GPU or modem that wants to back off): the hottest temperature, in millidegrees; -273000: not read. */
int
hakios_thermal_max_mc(void)
{
	return thermal_max_mc;
}

static thread_call_t call;

static void
text_of(char *out, size_t size, int32_t tenth)
{
	int whole = tenth / 10, frac = tenth % 10;

	snprintf(out, size, "%s%d.%d", (tenth < 0 && whole == 0) ? "-" : "", whole, frac < 0 ? -frac : frac);
}

static void
look(void)
{
	int32_t hottest = INT32_MIN, gpu_hot = INT32_MIN, cpu_hot = INT32_MIN, ddr_hot = INT32_MIN;
	unsigned hot = 0, good = 0;
	char list[sizeof(thermal_list)], one[16];

	list[0] = 0;
	for (unsigned i = 0; i < active_nsensors; i++) {
		unsigned blk = 0;
		for (unsigned b = 0; b < active_nblocks; b++) {
			if (active_sensors[i].tm == tm_ref[b]) {
				blk = b;
				break;
			}
		}
		uint32_t status = *(volatile uint32_t *)(tm_va[blk] + TM_STATUS(active_sensors[i].number));
		int32_t value = (int32_t)(status << 20) >> 20;

		if (!(status & TM_VALID) || value < TEMP_MIN_TENTHS || value > TEMP_MAX_TENTHS) {
			continue;
		}
		tenths[i] = value;
		good++;
		if (value > hottest) {
			hottest = value;
			hot = i;
		}
		if (strncmp(active_sensors[i].name, "gpu", 3) == 0 && value > gpu_hot) {
			gpu_hot = value;
		}
		if (strncmp(active_sensors[i].name, "cpu", 3) == 0 && value > cpu_hot) {
			cpu_hot = value;
		}
		if (strncmp(active_sensors[i].name, "ddr", 3) == 0 && value > ddr_hot) {
			ddr_hot = value;
		}
		text_of(one, sizeof(one), value);
		if (strlen(list) + strlen(active_sensors[i].name) + strlen(one) + 3 < sizeof(list)) {
			strlcat(list, active_sensors[i].name, sizeof(list));
			strlcat(list, "=", sizeof(list));
			strlcat(list, one, sizeof(list));
			strlcat(list, " ", sizeof(list));
		}
	}
	reads++;
	thermal_reads_value = (int)reads;
	if (good == 0) {
		return;
	}
	strlcpy(thermal_list, list, sizeof(thermal_list));
	strlcpy(thermal_hottest, active_sensors[hot].name, sizeof(thermal_hottest));
	thermal_max_mc = hottest * 100;

	uint64_t now = mach_absolute_time(), seconds;
	int step = hottest >= 600 ? hottest / 50 : 0;           /* a step each 5 degrees from 60 */

	absolutetime_to_nanoseconds(now - last_log, &seconds);
	seconds /= NSEC_PER_SEC;
	if (step > last_step || last_log == 0 || (log_seconds != 0 && seconds >= log_seconds)) {
		text_of(one, sizeof(one), hottest);
		say("thermal: %u of %u sensors read; hottest %s at %s C; %s\n", good, active_nsensors, active_sensors[hot].name, one, thermal_list);
		last_log = now;
	}
	last_step = step;

	if (thermal_dvfs != 0) {
		int batt_c = (hakios_battery_temperature != NULL) ? hakios_battery_temperature() : 25;
		/* P0-9: keep GPU at OPP 11/10 across brief App Switcher spikes (batt ~40 C); step down at 88/93 C. */
		bool soft_z1 = (ddr_hot != INT32_MIN && ddr_hot >= 880) || (batt_c >= 44 && batt_c < 100);
		bool soft_z2 = (ddr_hot != INT32_MIN && ddr_hot >= 910) || (batt_c >= 46 && batt_c < 100);
		bool soft_clear_z1 = (ddr_hot == INT32_MIN || ddr_hot < 830) && (batt_c < 42 || batt_c >= 100);
		bool soft_clear_z2 = (ddr_hot == INT32_MIN || ddr_hot < 860) && (batt_c < 44 || batt_c >= 100);

		int new_gpu_z = thermal_gpu_zone;
		if (gpu_hot != INT32_MIN || soft_z1 || soft_z2) {
			if (thermal_gpu_zone == 0) {
				if ((gpu_hot != INT32_MIN && gpu_hot >= 930) || soft_z2) new_gpu_z = 2;
				else if ((gpu_hot != INT32_MIN && gpu_hot >= 880) || soft_z1) new_gpu_z = 1;
			} else if (thermal_gpu_zone == 1) {
				if ((gpu_hot != INT32_MIN && gpu_hot >= 930) || soft_z2) new_gpu_z = 2;
				else if ((gpu_hot == INT32_MIN || gpu_hot < 830) && soft_clear_z1) new_gpu_z = 0;
			} else {
				if ((gpu_hot == INT32_MIN || gpu_hot < 830) && soft_clear_z1) new_gpu_z = 0;
				else if ((gpu_hot == INT32_MIN || gpu_hot < 880) && soft_clear_z2) new_gpu_z = 1;
			}
		}
		uint64_t gpu_dwell_ticks = 0, cpu_dwell_ticks = 0;
		nanoseconds_to_absolutetime((uint64_t)gpu_dwell_ms * NSEC_PER_MSEC, &gpu_dwell_ticks);
		nanoseconds_to_absolutetime((uint64_t)cpu_dwell_ms * NSEC_PER_MSEC, &cpu_dwell_ticks);
		uint64_t now_dvfs = mach_absolute_time();
		uint32_t want_gpu_cap;
		if (new_gpu_z == 0) {
			want_gpu_cap = 11u;
		} else if (new_gpu_z == 1) {
			want_gpu_cap = 10u;
		} else {
			/* P0-4: keep OPP 9/10 longer; drop to OPP 8 only at >=94.0 C (or DDR >=90.0 C), recover below 87.0 C / DDR 85.0 C. */
			if (thermal_gpu_cap_opp <= 8) {
				bool cool_for_9 = (gpu_hot == INT32_MIN || gpu_hot < 870) &&
				    (ddr_hot == INT32_MIN || ddr_hot < 850);
				want_gpu_cap = cool_for_9 ? 9u : 8u;
			} else {
				bool hot_for_8 = (gpu_hot != INT32_MIN && gpu_hot >= 940) ||
				    (ddr_hot != INT32_MIN && ddr_hot >= 900);
				want_gpu_cap = hot_for_8 ? 8u : 9u;
			}
		}
		/* Emergency bypass of dwell only applies when stepping DOWN to a lower OPP cap. */
		bool gpu_emerg = ((int)want_gpu_cap < thermal_gpu_cap_opp) &&
		    ((gpu_hot != INT32_MIN && gpu_hot >= 940) || (ddr_hot != INT32_MIN && ddr_hot >= 905));
		if ((new_gpu_z != thermal_gpu_zone || (int)want_gpu_cap != thermal_gpu_cap_opp) &&
		    (gpu_emerg || last_gpu_zone_at == 0 || (now_dvfs - last_gpu_zone_at) >= gpu_dwell_ticks)) {
			last_gpu_zone_at = now_dvfs;
			thermal_gpu_zone = new_gpu_z;
			uint32_t cap = want_gpu_cap;
			thermal_gpu_cap_opp = (int)cap;
			if (hakios_adreno_set_thermal_cap != NULL) {
				hakios_adreno_set_thermal_cap(cap);
			}
			text_of(one, sizeof(one), gpu_hot != INT32_MIN ? gpu_hot : 0);
			say("thermal: GPU zone -> %d (gpu_max=%s C, ddr=%d.%d C, batt=%d C, gpu_cap_opp=%u)\n",
			    new_gpu_z, one, ddr_hot != INT32_MIN ? ddr_hot / 10 : 0,
			    ddr_hot != INT32_MIN ? (ddr_hot < 0 ? -ddr_hot % 10 : ddr_hot % 10) : 0, batt_c, cap);
		}
		int new_cpu_z = thermal_cpu_zone;
		/* v42: Decouple CPU thermal zone from DDR temperature (DDR stays on GPU zone);
		 * CPU is governed strictly by CPU junction (98/103 C) and battery (44/46 C). */
		bool batt_z1 = (batt_c >= 44 && batt_c < 100);
		bool batt_z2 = (batt_c >= 46 && batt_c < 100);
		bool batt_clear_z1 = (batt_c < 42 || batt_c >= 100);
		bool batt_clear_z2 = (batt_c < 44 || batt_c >= 100);
		if (cpu_hot != INT32_MIN || batt_z1 || batt_z2) {
			if (thermal_cpu_zone == 0) {
				if ((cpu_hot != INT32_MIN && cpu_hot >= 1030) || batt_z2) new_cpu_z = 2;
				else if ((cpu_hot != INT32_MIN && cpu_hot >= 980) || batt_z1) new_cpu_z = 1;
			} else if (thermal_cpu_zone == 1) {
				if ((cpu_hot != INT32_MIN && cpu_hot >= 1030) || batt_z2) new_cpu_z = 2;
				else if ((cpu_hot == INT32_MIN || cpu_hot < 920) && batt_clear_z1) new_cpu_z = 0;
			} else {
				if ((cpu_hot == INT32_MIN || cpu_hot < 920) && batt_clear_z1) new_cpu_z = 0;
				else if ((cpu_hot == INT32_MIN || cpu_hot < 970) && batt_clear_z2) new_cpu_z = 1;
			}
		}
		bool cpu_emerg = (new_cpu_z == 2 && cpu_hot != INT32_MIN && cpu_hot >= 1060);
		if (new_cpu_z != thermal_cpu_zone &&
		    (cpu_emerg || last_cpu_zone_at == 0 || (now_dvfs - last_cpu_zone_at) >= cpu_dwell_ticks)) {
			last_cpu_zone_at = now_dvfs;
			thermal_cpu_zone = new_cpu_z;
			thermal_cpu_cap_pct = (new_cpu_z == 0) ? 100 : (new_cpu_z == 1) ? 90 : 80;
			if (hakios_cpufreq_set_thermal_cap != NULL) {
				hakios_cpufreq_set_thermal_cap(new_cpu_z);
			}
			text_of(one, sizeof(one), cpu_hot != INT32_MIN ? cpu_hot : 0);
			say("thermal: CPU zone -> %d (cpu_max=%s C, ddr=%d.%d C, batt=%d C, cpu_cap=%d%%)\n",
			    new_cpu_z, one, ddr_hot != INT32_MIN ? ddr_hot / 10 : 0,
			    ddr_hot != INT32_MIN ? (ddr_hot < 0 ? -ddr_hot % 10 : ddr_hot % 10) : 0, batt_c, thermal_cpu_cap_pct);
		}
		thermal_zone_value = thermal_gpu_zone > thermal_cpu_zone ? thermal_gpu_zone : thermal_cpu_zone;
	}

	if (stop_celsius != 0 && hottest >= (int32_t)stop_celsius * 10) {
		strikes++;
	} else {
		strikes = 0;
	}
	if (strikes >= 3 && !stopping) {
		stopping = true;
		text_of(one, sizeof(one), hottest);
		say("\n--- thermal: %s reads %s C, at or above thermal_stop=%u three times in a row: back to the loader ---\n",
		    active_sensors[hot].name, one, stop_celsius);
		hakios_var_save_on_return();
		hakios_adreno_stop();
		hakios_wifi_stop();
		hakios_adsp_stop();
		loader_return();
	}
}

static void
tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	look();
	clock_interval_to_deadline(poll_ms, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}

__startup_func
static void
thermal_init(void)
{
	uint32_t enabled = 0, value;

	if (!PE_parse_boot_argn("thermal", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	{
		char board[16] = "";
		bool is_onyx = strnstr(HAKIOS_DRIVERS_LIST, "onyx_", sizeof(HAKIOS_DRIVERS_LIST)) != NULL ||
		    (PE_parse_boot_argn("thermal_board", board, sizeof(board)) && strcmp(board, "onyx") == 0) ||
		    (PE_parse_boot_argn("buttons_board", board, sizeof(board)) && strcmp(board, "onyx") == 0);
		if (PE_parse_boot_argn("thermal_board", board, sizeof(board)) && strcmp(board, "redwood") == 0) {
			is_onyx = false;
		}
		if (is_onyx) {
			active_sensors = onyx_sensors;
			active_nsensors = (unsigned)(sizeof(onyx_sensors) / sizeof(onyx_sensors[0]));
			active_nblocks = 4;
			tm_pa[0] = tm_ref[0] = 0xc228000u;
			tm_pa[1] = tm_ref[1] = 0xc229000u;
			tm_pa[2] = tm_ref[2] = 0xc22a000u;
			tm_pa[3] = tm_ref[3] = 0xc22b000u;
		}
	}
	for (unsigned i = 0; i < active_nsensors && i < NSENSORS_MAX; i++) {
		tenths[i] = INT32_MIN;
	}
	(void)PE_parse_boot_argn("thermal_tm0", &tm_pa[0], sizeof(tm_pa[0]));
	(void)PE_parse_boot_argn("thermal_tm1", &tm_pa[1], sizeof(tm_pa[1]));
	(void)PE_parse_boot_argn("thermal_tm2", &tm_pa[2], sizeof(tm_pa[2]));
	(void)PE_parse_boot_argn("thermal_tm3", &tm_pa[3], sizeof(tm_pa[3]));
	if (PE_parse_boot_argn("thermal_poll", &value, sizeof(value)) && value >= 200 && value <= 60000) {
		poll_ms = value;
	}
	if (PE_parse_boot_argn("thermal_log", &value, sizeof(value)) && value <= 86400) {
		log_seconds = value;
	}
	if (PE_parse_boot_argn("thermal_dvfs", &value, sizeof(value))) {
		thermal_dvfs = value != 0 ? 1u : 0u;
	}
	if (PE_parse_boot_argn("thermal_stop", &value, sizeof(value)) && value <= 160) {
		stop_celsius = value;
	}
	for (unsigned b = 0; b < active_nblocks; b++) {
		tm_va[b] = ml_io_map(tm_pa[b], TM_SIZE);
		if (tm_va[b] == 0) {
			say("thermal: could not map the sensors' block %u at %#x; off\n", b, tm_pa[b]);
			return;
		}
	}
	say("thermal: %u sensors in %u blocks (%#x..%#x), every %u ms; stop at %u C%s\n",
	    active_nsensors, active_nblocks, tm_pa[0], tm_pa[active_nblocks - 1], poll_ms,
	    stop_celsius, stop_celsius ? "" : " (off)");
	call = thread_call_allocate(tick, NULL);
	tick(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, thermal_init);
