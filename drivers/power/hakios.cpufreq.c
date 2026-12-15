/*
 * The clock speed of the processor cores the kernel runs on, on the POCO X5 Pro (redwood).
 * Only with boot-arg cpufreq=1: the addresses are this phone's.
 *
 * The boot loader leaves each group of cores at a modest frequency and expects the operating
 * system to ask for more. On this SoC that is one register write: the hardware ("EPSS") has
 * a table of frequencies per group and switches the clock source and the supply voltage by
 * itself when told which row is wanted. There is no reason for us ever to want less than the
 * top row, for every group that has a core of ours in it (one core, unless boot-arg cpus=N
 * says more).
 *
 * Register layout: Linux drivers/cpufreq/qcom-cpufreq-hw.c ("epss" variant).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
extern bool hakios_adreno_is_idle(void) __attribute__((weak));
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);

/*
 * The loader's log as well: this runs early, and the kernel's own log of a run keeps only its end. With
 * interrupts off -- on the way back to the loader (hakios_ddr_quiesce()) -- the loader's log only: the
 * kernel's console may not be written there, and printf was a panic ("Console I/O from interrupt-disabled
 * context") at the end of every run once the memory vote was taken away on the way back.
 */
static void
tell(const char *format, ...) __printflike(1, 2);

static void
tell(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
}

#define EPSS_PHYS               0x18591000UL    /* SC7280: three groups ("domains") of 0x1000: small cores, big, biggest */
#define EPSS_SM8735_PHYS        0x17d91000UL    /* SM8735: four groups of 0x1000 (0,1 -> 0; 5,6 -> 1; 7 -> 2; 2,3,4 -> 3) */
#define EPSS_DOMAIN_SIZE        0x1000UL
#define EPSS_MAX_DOMAINS        4

static bool
is_sm8735(void)
{
	char version[128] = "";

	return PE_parse_boot_argn("hakios_kver", version, sizeof(version)) &&
	    strnstr(version, "-sm8735-", sizeof(version)) != NULL;
}

static vm_offset_t
epss_phys_base(void)
{
	return is_sm8735() ? EPSS_SM8735_PHYS : EPSS_PHYS;
}

static uint32_t
epss_domain_count(void)
{
	return is_sm8735() ? 4u : 3u;
}
#define EPSS_ENABLE             0x00            /* [0]: hardware controls this domain */
#define EPSS_CORE_COUNT(entry)  (((entry) >> 16) & 7u)
#define EPSS_DOMAIN_STATE       0x20            /* [7:0] active L-val (multiples of 19.2 MHz) */
#define EPSS_FREQ_TABLE         0x100           /* a word per row: [31:30] clock source, [7:0] multiple of 19.2 MHz */
#define EPSS_TABLE_ROWS         40
#define EPSS_PERF_STATE         0x320           /* the row that is wanted */
#define XO_KHZ                  19200
#define ALTERNATE_KHZ           300000          /* source 0: a fixed 300 MHz */

/* How fast a simple loop runs, in thousands of iterations per millisecond. */
static uint32_t
loop_speed(void)
{
	volatile uint64_t sink = 0;
	uint64_t start = mach_absolute_time(), nanos;

	for (uint32_t i = 0; i < 2000000; i++) {
		sink += i;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	return nanos ? (uint32_t)(2000000ULL * 1000 / nanos) : 0;
}

/* The group of the core with that number in its MPIDR (the device tree's "reg": the number is the second field). */
static uint32_t
domain_of(uint32_t phys_id)
{
	uint32_t core = (phys_id >> 8) & 0xff;

	if (is_sm8735()) {
		/* SM8735 DT qcom,freq-domain: cpu0..1 -> 0, cpu2..4 -> 3, cpu5..6 -> 1, cpu7 (X4) -> 2 */
		if (core <= 1) return 0;
		if (core <= 4) return 3;
		if (core <= 6) return 1;
		return 2;
	}
	return core < 4 ? 0 : core < 7 ? 1 : 2;
}

static vm_offset_t epss_saved_base[4];
static uint32_t epss_saved_top[4];
static uint32_t epss_saved_rows[4];
static uint32_t epss_cur_row[4];
static uint32_t epss_gov_on = 1;
static uint32_t epss_gov_main_min_mhz = 950;
static uint32_t epss_gov_prime_min_mhz = 950;
static uint32_t epss_gov_silver_min_mhz = 900;
static volatile uint64_t cpu_boost_until = 0;
static int epss_thermal_zone = 0;
static int epss_cap_pct = 100;

static uint32_t
epss_row_khz(vm_offset_t base, uint32_t row)
{
	uint32_t entry = *(volatile uint32_t *)(base + EPSS_FREQ_TABLE + 4 * row);

	return (entry >> 30) ? XO_KHZ * (entry & 0xff) : ALTERNATE_KHZ;
}

static void
raise_domain(uint32_t domain, uint32_t cores, bool dry_run)
{
	uint32_t top = 0, top_khz = 0, was, was_khz = 0;
	uint32_t allow_turbo = 0;
	vm_offset_t base;

	base = ml_io_map(epss_phys_base() + domain * EPSS_DOMAIN_SIZE, EPSS_DOMAIN_SIZE);
	if ((*(volatile uint32_t *)(base + EPSS_ENABLE) & 1u) == 0) {
		tell("cpufreq: group %u (%u cores): EPSS disabled, skipping\n", domain, cores);
		return;
	}
	allow_turbo = is_sm8735() ? 1u : 0u;
	PE_parse_boot_argn("cpufreq_turbo", &allow_turbo, sizeof(allow_turbo));
	uint32_t domain_max_cores = 0, prev_khz = 0;
	for (uint32_t row = 0; row < EPSS_TABLE_ROWS; row++) {
		uint32_t entry = *(volatile uint32_t *)(base + EPSS_FREQ_TABLE + 4 * row);
		uint32_t khz = epss_row_khz(base, row);
		if (row > 0 && khz <= prev_khz) {
			break;
		}
		prev_khz = khz;
		uint32_t cc = EPSS_CORE_COUNT(entry);
		if (cc > domain_max_cores) {
			domain_max_cores = cc;
		}
	}
	prev_khz = 0;
	for (uint32_t row = 0; row < EPSS_TABLE_ROWS; row++) {
		uint32_t entry = *(volatile uint32_t *)(base + EPSS_FREQ_TABLE + 4 * row);
		uint32_t khz = epss_row_khz(base, row);

		if (row > 0 && khz <= prev_khz) {
			break;                  /* the table ends by repeating its last row */
		}
		prev_khz = khz;
		/* Only skip single-core turbo rows on multi-core domains; single-core prime (X4) has core_count==1 on every row. */
		if (!allow_turbo && domain_max_cores > 1 && EPSS_CORE_COUNT(entry) == 1 && row > 0) {
			continue;               /* skip single-core turbo row unless cpufreq_turbo=1 */
		}
		/* Soft thermal ceilings (P0-4): Prime X4 (d=2) 2000 MHz, Main A720 (d=1,3) 2550 MHz, Silver/WiFi (d=0) 1800 MHz. */
		if (domain == 2 && row > 0) {
			uint32_t prime_mhz = 2000;
			PE_parse_boot_argn("cpufreq_prime_mhz", &prime_mhz, sizeof(prime_mhz));
			if (prime_mhz != 0 && khz > prime_mhz * 1000u) {
				continue;
			}
		}
		if ((domain == 1 || domain == 3) && row > 0) {
			uint32_t main_mhz = 2550;
			PE_parse_boot_argn("cpufreq_main_mhz", &main_mhz, sizeof(main_mhz));
			if (main_mhz != 0 && khz > main_mhz * 1000u) {
				continue;
			}
		}
		if (domain == 0 && row > 0) {
			uint32_t silver_mhz = 1800;
			PE_parse_boot_argn("cpufreq_silver_mhz", &silver_mhz, sizeof(silver_mhz));
			if (silver_mhz != 0 && khz > silver_mhz * 1000u) {
				continue;
			}
		}
		top = row;
		top_khz = khz;
	}
	was = *(volatile uint32_t *)(base + EPSS_PERF_STATE);
	if (was < EPSS_TABLE_ROWS) {
		was_khz = epss_row_khz(base, was);
	}
	if (top_khz == 0 || top_khz > 5000000) {
		tell("cpufreq: group %u (%u cores): unexpected table (top=%u khz=%u, was=%u), skipping\n",
		    domain, cores, top, top_khz, was);
		return;
	}
	if (domain < 4) {
		epss_saved_base[domain] = base;
		epss_saved_top[domain] = top;
		epss_saved_rows[domain] = top + 1;
		epss_cur_row[domain] = top;
	}
	uint32_t dstate_pre = *(volatile uint32_t *)(base + EPSS_DOMAIN_STATE);
	uint32_t cur_mhz_pre = ((dstate_pre & 0xffu) * XO_KHZ) / 1000u;
	bool lowering = (was > top);
	if (dry_run || (was == top && cur_mhz_pre + 50u >= top_khz / 1000u && cur_mhz_pre <= top_khz / 1000u + 50u)) {
		tell("cpufreq: group %u (%u of our cores, max=%u): row %u (%u MHz) target %u (%u MHz) [%s], dstate=%#x (%u MHz)\n",
		    domain, cores, domain_max_cores, was, was_khz / 1000, top, top_khz / 1000,
		    dry_run ? "dry-run" : "unchanged", dstate_pre, cur_mhz_pre);
		return;
	}
	/* Force EPSS write even when PERF_STATE == top if live dstate PLL is off target. */
	if (was == top && top > 0) {
		*(volatile uint32_t *)(base + EPSS_PERF_STATE) = top - 1;
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	*(volatile uint32_t *)(base + EPSS_PERF_STATE) = top;
	uint32_t dstate = 0, cur_mhz = 0;
	for (unsigned wait_ms = 0; wait_ms < 15; wait_ms++) {
		delay_for_interval(1, NSEC_PER_MSEC);
		dstate = *(volatile uint32_t *)(base + EPSS_DOMAIN_STATE);
		cur_mhz = ((dstate & 0xffu) * XO_KHZ) / 1000u;
		if (lowering ? (cur_mhz <= top_khz / 1000u + 50u) : (cur_mhz + 50u >= top_khz / 1000u)) {
			break;
		}
	}
	uint32_t now = *(volatile uint32_t *)(base + EPSS_PERF_STATE);
	tell("cpufreq: group %u (%u of our cores): row %u (%u MHz) -> %u (%u MHz), readback row=%u hwrow=%u dstate=%#x (%u MHz)\n",
	    domain, cores, was, was_khz / 1000, top, top_khz / 1000, now, (dstate >> 8) & 0xffu, dstate, cur_mhz);
}

static uint32_t epss_row_for_max_khz(vm_offset_t base, uint32_t top, uint32_t max_khz);
static thread_call_t epss_prime_retry_call;

static void
epss_prime_retry(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	if (epss_saved_base[2] == 0) {
		return;
	}
	uint32_t target = epss_saved_top[2];
	if (epss_thermal_zone == 1) {
		target = epss_row_for_max_khz(epss_saved_base[2], epss_saved_top[2], 2200000u);
	} else if (epss_thermal_zone >= 2) {
		target = epss_row_for_max_khz(epss_saved_base[2], epss_saved_top[2], 1900000u);
	}
	/* Toggle target-1 -> target once boot floor releases */
	if (target > 0) {
		*(volatile uint32_t *)(epss_saved_base[2] + EPSS_PERF_STATE) = target - 1;
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	*(volatile uint32_t *)(epss_saved_base[2] + EPSS_PERF_STATE) = target;
	delay_for_interval(5, NSEC_PER_MSEC);
	uint32_t dstate = *(volatile uint32_t *)(epss_saved_base[2] + EPSS_DOMAIN_STATE);
	uint32_t cur_mhz = ((dstate & 0xffu) * XO_KHZ) / 1000u;
	tell("cpufreq: group 2 delayed re-apply target=%u (%u MHz) -> hwrow=%u dstate=%#x (%u MHz)\n",
	    target, epss_row_khz(epss_saved_base[2], target) / 1000u, (dstate >> 8) & 0xffu, dstate, cur_mhz);
}

static uint32_t
epss_row_for_max_khz(vm_offset_t base, uint32_t top, uint32_t max_khz)
{
	uint32_t best = 0;
	for (uint32_t r = 0; r <= top; r++) {
		uint32_t khz = epss_row_khz(base, r);
		if (khz <= max_khz) {
			best = r;
		}
	}
	return best;
}

static uint32_t
epss_domain_cap_row(uint32_t d)
{
	uint32_t top = epss_saved_top[d];
	if (epss_saved_base[d] == 0) {
		return 0;
	}
	if (epss_thermal_zone == 1 && d == 2) {
		uint32_t r = epss_row_for_max_khz(epss_saved_base[d], top, 1920000u);
		return r <= top ? r : top;
	}
	if (epss_thermal_zone >= 2 && d >= 1) {
		uint32_t cap_khz = (d == 2) ? 1800000u : 2300000u;
		uint32_t r = epss_row_for_max_khz(epss_saved_base[d], top, cap_khz);
		return r <= top ? r : top;
	}
	return top;
}

void
hakios_cpufreq_set_thermal_cap(int zone)
{
	if (zone < 0) zone = 0;
	if (zone > 2) zone = 2;
	if (zone == epss_thermal_zone) {
		return;
	}
	epss_thermal_zone = zone;
	epss_cap_pct = (zone == 0) ? 100 : (zone == 1) ? 90 : 80;
	/* Never throttle domain 0 (Silver / CPU0 Wi-Fi). On SM8735: 1,3 = Gold A720, 2 = Prime X4.
	 * P0-5: only clamp downward (never wake idle domains to max cap), and always clamp <= epss_saved_top[d]. */
	uint32_t live_mhz[4] = { 0, 0, 0, 0 };
	uint32_t hw_row[4] = { 0, 0, 0, 0 };
	for (uint32_t d = 1; d < 4; d++) {
		if (epss_saved_base[d] == 0) {
			continue;
		}
		uint32_t cap = epss_domain_cap_row(d);
		uint32_t cur = epss_cur_row[d];
		if (cur > cap) {
			/* If Prime X4 (d==2) latched above cap, toggle cap-1 -> cap to force EPSS relatch. */
			if (d == 2 && cap > 0) {
				*(volatile uint32_t *)(epss_saved_base[d] + EPSS_PERF_STATE) = cap - 1;
			}
			*(volatile uint32_t *)(epss_saved_base[d] + EPSS_PERF_STATE) = cap;
			epss_cur_row[d] = cap;
		}
		uint32_t ds = *(volatile uint32_t *)(epss_saved_base[d] + EPSS_DOMAIN_STATE);
		hw_row[d] = (ds >> 8) & 0xffu;
		live_mhz[d] = ((ds & 0xffu) * XO_KHZ) / 1000u;
	}
	tell("cpufreq: thermal cap zone=%d live MHz: d1=%u(hw%u) d2=%u(hw%u) d3=%u(hw%u)\n",
	    zone, live_mhz[1], hw_row[1], live_mhz[2], hw_row[2], live_mhz[3], hw_row[3]);
}

int
hakios_cpufreq_cap_pct(void)
{
	return epss_cap_pct;
}

static uint32_t
epss_domain_floor_row(uint32_t d, uint32_t cap_row)
{
	uint32_t min_mhz = (d == 0) ? epss_gov_silver_min_mhz :
	    (d == 2) ? epss_gov_prime_min_mhz : epss_gov_main_min_mhz;
	uint32_t row = epss_row_for_max_khz(epss_saved_base[d], cap_row, min_mhz * 1000u);
	return row <= cap_row ? row : cap_row;
}

/* Dynamic load-based EPSS CPU governor (modeled on ios-hyper scmi_perf.c ef33be6).
 * Scales A720/X4 down to floor after 100 ms of quiet (4 x 25 ms looks), jumps up
 * immediately on load >= 60%/75% or on touch boost. Reduces idle CPU heat so gpu-2 stays cool. */
#define CPU_GOV_LOOK_MS         25u
#define CPU_GOV_DOWN_LOOKS      4u      /* 100 ms quiet before stepping down */
#define CPU_GOV_SAY_MS          30000u

static void
epss_gov_thread(__unused void *param, __unused wait_result_t result)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_was[16] = { 0 };
	uint64_t then = mach_absolute_time(), said = then;
	uint32_t down[4] = { 0 }, down_most[4] = { 0 }, sets[4] = { 0 };
	uint32_t min_mhz_seen[4] = { 99999, 99999, 99999, 99999 };
	uint32_t max_mhz_seen[4] = { 0 };

	for (unsigned int i = 0; i < topology->num_cpus && i < 16; i++) {
		ml_cpu_idle_time((int)i, &idle_was[i]);
	}
	tell("cpufreq: dynamic EPSS governor started (look=%ums, down=%ums, min=%u/%u/%u MHz)\n",
	    CPU_GOV_LOOK_MS, CPU_GOV_LOOK_MS * CPU_GOV_DOWN_LOOKS,
	    epss_gov_silver_min_mhz, epss_gov_main_min_mhz, epss_gov_prime_min_mhz);

	for (;;) {
		delay_for_interval(CPU_GOV_LOOK_MS, NSEC_PER_MSEC);
		uint64_t now = mach_absolute_time();
		uint64_t dt = now - then;
		then = now;
		if (dt == 0) {
			continue;
		}
		uint32_t busiest[4] = { 0 };
		bool present[4] = { false, false, false, false };
		for (unsigned int i = 0; i < topology->num_cpus && i < 16; i++) {
			uint32_t d = domain_of(topology->cpus[i].phys_id);
			if (d >= 4 || epss_saved_base[d] == 0) {
				continue;
			}
			present[d] = true;
			uint64_t idle = 0;
			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			uint64_t didle = idle >= idle_was[i] ? (idle - idle_was[i]) : 0;
			idle_was[i] = idle;
			uint64_t busy = dt > didle ? (dt - didle) : 0;
			uint32_t pct = (uint32_t)((busy * 100ULL) / dt);
			if (pct > busiest[d]) {
				busiest[d] = pct;
			}
		}
		bool boosted = (now < __atomic_load_n(&cpu_boost_until, __ATOMIC_ACQUIRE));
		for (uint32_t d = 0; d < 4; d++) {
			if (!present[d] || epss_saved_base[d] == 0) {
				continue;
			}
			uint32_t cap = epss_domain_cap_row(d);
			uint32_t floor = epss_domain_floor_row(d, cap);
			uint32_t at = epss_cur_row[d];
			if (at > epss_saved_top[d]) {
				at = cap;
			}
			uint32_t want;
			if (boosted && d != 2) {
				want = cap;
			} else {
				uint32_t jump = (d == 2) ? 75u : 60u;
				if (busiest[d] >= jump) {
					want = cap;
				} else {
					uint32_t cur_khz = epss_row_khz(epss_saved_base[d], at);
					uint32_t need_khz = (uint32_t)(((uint64_t)cur_khz * busiest[d] * 130ULL) / 10000ULL);
					want = floor;
					while (want < cap && epss_row_khz(epss_saved_base[d], want) < need_khz) {
						want++;
					}
				}
			}
			if (want >= at || at > cap) {
				if (want > cap) want = cap;
				down[d] = 0;
				down_most[d] = 0;
			} else {
				if (want > down_most[d]) down_most[d] = want;
				if (++down[d] < CPU_GOV_DOWN_LOOKS) {
					want = at;
				} else {
					want = down_most[d];
					down[d] = 0;
					down_most[d] = 0;
				}
			}
			if (want != at) {
				*(volatile uint32_t *)(epss_saved_base[d] + EPSS_PERF_STATE) = want;
				epss_cur_row[d] = want;
				sets[d]++;
			} else if (d == 2) {
				uint32_t hw = (*(volatile uint32_t *)(epss_saved_base[2] + EPSS_DOMAIN_STATE) >> 8) & 0xffu;
				if (hw > cap) {
					if (want > 0) {
						*(volatile uint32_t *)(epss_saved_base[2] + EPSS_PERF_STATE) = want - 1;
					}
					*(volatile uint32_t *)(epss_saved_base[2] + EPSS_PERF_STATE) = want;
				}
			}
			uint32_t mhz = epss_row_khz(epss_saved_base[d], epss_cur_row[d]) / 1000u;
			if (mhz < min_mhz_seen[d]) min_mhz_seen[d] = mhz;
			if (mhz > max_mhz_seen[d]) max_mhz_seen[d] = mhz;
		}
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(now - said, &ns);
		if (ns >= (uint64_t)CPU_GOV_SAY_MS * NSEC_PER_MSEC) {
			tell("cpufreq gov: d0=%u-%u(%u) d1=%u-%u(%u) d2=%u-%u(%u) d3=%u-%u(%u) MHz\n",
			    min_mhz_seen[0] < 99999 ? min_mhz_seen[0] : 0, max_mhz_seen[0], sets[0],
			    min_mhz_seen[1] < 99999 ? min_mhz_seen[1] : 0, max_mhz_seen[1], sets[1],
			    min_mhz_seen[2] < 99999 ? min_mhz_seen[2] : 0, max_mhz_seen[2], sets[2],
			    min_mhz_seen[3] < 99999 ? min_mhz_seen[3] : 0, max_mhz_seen[3], sets[3]);
			for (uint32_t d = 0; d < 4; d++) {
				min_mhz_seen[d] = 99999;
				max_mhz_seen[d] = 0;
				sets[d] = 0;
			}
			said = now;
		}
	}
}

/*
 * Boot-arg membench=1: how fast this processor reads, writes and copies memory, in MB a second
 * (32 MB at a time, far more than any cache): what the memory's clock allows a processor, which
 * nobody here asks to be raised.
 */
static void
memory_bench(void)
{
	const vm_size_t size = 32u << 20;
	vm_offset_t a = 0, b = 0;
	uint64_t began, ns[3] = { 0, 0, 0 };
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		printf("membench: no memory\n");
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	for (int round = 0; round < 4; round++) {
		uint64_t t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[2] += t;
	}
	tell("membench: on core %llu: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n",
	    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff, 4ull * (size >> 20) * 1000000000ull / ns[0],
	    4ull * (size >> 20) * 1000000000ull / ns[1], 4ull * (size >> 20) * 1000000000ull / ns[2]);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/*
 * Boot-arg membench=2: the same on every core of ours at once (a thread each, started together, 16 MB
 * at a time), 2 s after this starts, so that all the cores are up: the sum of what they get is what
 * the memory gives at the clock it has been left at.
 */
#define BENCH_THREADS   8
static struct {
	volatile uint32_t ready, go, done;
	uint64_t ns[BENCH_THREADS][3];
	uint32_t core[BENCH_THREADS];
} bench;

static void
bench_thread(void *arg, wait_result_t wr __unused)
{
	const vm_size_t size = 16u << 20;
	uintptr_t index = (uintptr_t)arg;
	vm_offset_t a = 0, b = 0;
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		os_atomic_inc(&bench.ready, relaxed);
		os_atomic_inc(&bench.done, relaxed);
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	os_atomic_inc(&bench.ready, relaxed);
	while (!os_atomic_load(&bench.go, acquire)) {
	}
	bench.core[index] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	for (int round = 0; round < 4; round++) {
		uint64_t began, t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][2] += t;
	}
	os_atomic_inc(&bench.done, release);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

static void
bench_all(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t threads = MIN(ml_get_topology_info()->num_cpus, BENCH_THREADS);
	const uint64_t mb = 4 * 16;                     /* per thread and test */
	uint64_t total[3] = { 0, 0, 0 };

	delay_for_interval(2000, NSEC_PER_MSEC);
	for (uintptr_t i = 0; i < threads; i++) {
		thread_t thread;

		if (kernel_thread_start(bench_thread, (void *)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			os_atomic_inc(&bench.ready, relaxed);
			os_atomic_inc(&bench.done, relaxed);
		}
	}
	while (os_atomic_load(&bench.ready, relaxed) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	os_atomic_store(&bench.go, 1, release);
	while (os_atomic_load(&bench.done, acquire) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < threads; i++) {
		tell("membench: all at once: core %u: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", bench.core[i],
		    bench.ns[i][0] ? mb * 1000000000ull / bench.ns[i][0] : 0, bench.ns[i][1] ? mb * 1000000000ull / bench.ns[i][1] : 0,
		    bench.ns[i][2] ? mb * 1000000000ull / bench.ns[i][2] : 0);
		for (int k = 0; k < 3; k++) {
			total[k] += bench.ns[i][k] ? mb * 1000000000ull / bench.ns[i][k] : 0;
		}
	}
	tell("membench: all %u at once, together: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", threads, total[0],
	    total[1], total[2]);
}

/*
 * Boot-arg cpuload=MS: every MS milliseconds, how busy each of our cores was meanwhile, in
 * percent, to the loader's log (tools/frames.py shows it per gesture):
 *   tl: u at US 7:NN 6:NN ... 1:NN      the core's number (as in its MPIDR), then its share
 * of the time it was not idle (interrupts included).
 */
static uint32_t load_every_ms;

static void
load_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		char line[192];
		int at;
		uint64_t now, us;

		delay_for_interval(load_every_ms, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		at = snprintf(line, sizeof(line), "tl: u at %llu", us / 1000);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (at < (int)sizeof(line) - 12) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
				    100 * busy / (now - then));
			}
		}
		then = now;
		hakios_tl("%s\n", line);
	}
}

static void
load_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("cpuload", &load_every_ms, sizeof(load_every_ms)) || load_every_ms == 0) {
		return;
	}
	if (kernel_thread_start(load_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Boot-arg ddr=1: the memory's bus clock managers ("BCM") in the command database the boot loader
 * left, with what is needed to vote for bandwidth on them -- only read. (membench=2 says the cores
 * together get no more from memory than one alone: 12 GB/s; nobody here votes for more.)
 */
#define CMD_DB_PHYS             0x80860000UL
#define CMD_DB_SM8735_PHYS      0x81c60000UL
#define CMD_DB_SIZE             0x20000UL

static vm_offset_t
cmd_db_phys(void)
{
	uint64_t addr = is_sm8735() ? CMD_DB_SM8735_PHYS : CMD_DB_PHYS;

	PE_parse_boot_argn("soc_cmd_db", &addr, sizeof(addr));
	return (vm_offset_t)addr;
}
#define CMD_DB_BCM              5               /* the kind of resource in a slave's id: bus clock managers */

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
struct cmd_db_bcm {                             /* a BCM's auxiliary data (Linux: struct bcm_db) */
	uint32_t unit;
	uint16_t width;
	uint8_t vcd, reserved;
};

/* (the same condition as the cores' clocks: the addresses are this phone's) */
static bool
cpufreq_wanted(void)
{
	uint32_t on = 0;

	return PE_parse_boot_argn("cpufreq", &on, sizeof(on)) && on != 0;
}

static void
ddr_look(void)
{
	/* (memory, not registers: mapped so that reads of any size and alignment are allowed) */
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(cmd_db_phys(), CMD_DB_SIZE);

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		tell("ddr: no command database\n");
		return;
	}
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			struct cmd_db_bcm aux = { 0 };
			char name[9] = { 0 };

			memcpy(name, entry[i].id, 8);
			/* (the data starts after the header, so the header counts: this keeps the read inside the mapped database) */
			if (entry[i].length >= sizeof(aux) &&
			    sizeof(*db) + slave->data_offset + entry[i].offset + sizeof(aux) <= CMD_DB_SIZE) {
				memcpy(&aux, db->data + slave->data_offset + entry[i].offset, sizeof(aux));
			}
			tell("ddr: BCM %-8s at %#x: unit %u, width %u, vcd %u (aux %u bytes)\n", name, entry[i].address, aux.unit,
			    aux.width, aux.vcd, entry[i].length);
		}
	}
}

/*
 * ... and what the boot loader's firmware left in the application processor's RPMh command slots
 * ("DRV 2"; Linux: rpmh-rsc.c): 2 active, 3 sleep, 3 wake slot sets and a control one, of 16 commands
 * each (sc7280's qcom,tcs-config): every command with an address, and which of them go to the BCMs
 * above -- the bandwidth it asked for, and that is in force whenever the processors are awake.
 */
#define RSC_PHYS                0x18220000UL
#define RSC_SM8735_PHYS         0x17a20000UL
#define RSC_SIZE                0x10000UL
#define RSC_TCS_OFFSET          0xd00UL
#define RSC_TCS_DIST            0x2a0UL
#define RSC_TCS(n, reg)         (RSC_TCS_OFFSET + RSC_TCS_DIST * (n) + (reg))
#define RSC_TCS_COUNT           9
#define RSC_CMDS                16

static vm_offset_t
rsc_phys(void)
{
	uint64_t addr = is_sm8735() ? RSC_SM8735_PHYS : RSC_PHYS;

	PE_parse_boot_argn("soc_rsc", &addr, sizeof(addr));
	return (vm_offset_t)addr;
}

static uint32_t
rsc_active_tcs(void)
{
	/* Active TCS 0 is first in apps_rsc drv-2 (matches hakios.goodix.c on both SC7280 and SM8735). */
	uint32_t tcs = 0u;

	PE_parse_boot_argn("ddr_tcs", &tcs, sizeof(tcs));
	return tcs;
}

static bool ddr_rsc_v3;
#define RSC_DRV_ID                      0x00
#define TCS_WAIT_FOR_COMPLETION         (ddr_rsc_v3 ? 0x20 : 0x10)
#define TCS_CONTROL                     (ddr_rsc_v3 ? 0x24 : 0x14)
#define TCS_STATUS                      (ddr_rsc_v3 ? 0x28 : 0x18)
#define TCS_CMD_ENABLE                  (ddr_rsc_v3 ? 0x2c : 0x1c)
#define TCS_CMD_MSGID(n)                (ddr_rsc_v3 ? 0x34 + 24 * (n) : 0x30 + 20 * (n))
#define TCS_CMD_ADDR(n)                 (ddr_rsc_v3 ? 0x38 + 24 * (n) : 0x34 + 20 * (n))
#define TCS_CMD_DATA(n)                 (ddr_rsc_v3 ? 0x3c + 24 * (n) : 0x38 + 20 * (n))

static void
ddr_slots(void)
{
	vm_offset_t rsc = ml_io_map(rsc_phys(), RSC_SIZE);
	uint32_t ver = (*(volatile uint32_t *)(rsc + RSC_DRV_ID) >> 16) & 0xff;
	ddr_rsc_v3 = ver >= 3;

	for (unsigned t = 0; t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = *(volatile uint32_t *)(rsc + RSC_TCS(t, TCS_CMD_ENABLE));

		for (unsigned c = 0; c < RSC_CMDS; c++) {
			uint32_t msgid = *(volatile uint32_t *)(rsc + RSC_TCS(t, TCS_CMD_MSGID(c)));
			uint32_t address = *(volatile uint32_t *)(rsc + RSC_TCS(t, TCS_CMD_ADDR(c)));
			uint32_t data = *(volatile uint32_t *)(rsc + RSC_TCS(t, TCS_CMD_DATA(c)));

			if (address == 0 && data == 0) {
				continue;
			}
			tell("ddr: slot set %u (%s) command %u%s: message %#x, address %#x, data %#x%s\n", t,
			    t < 2 ? "active" : t < 5 ? "sleep" : t < 8 ? "wake" : "control", c, enabled & (1u << c) ? " (on)" : "",
			    msgid, address, data, (address >> 16 & 0xf) == CMD_DB_BCM ? " <- a BCM" : "");
		}
	}
}

/*
 * The memory's bandwidth (on by default; boot-arg ddr=0: not): a vote through RPMh -- the most there
 * is -- on the bus clock managers of the memory controller (MC0: the memory's clock) and of the
 * shared hub in front of it with the system cache (SH0), as Linux's interconnect driver casts for
 * a busy GPU (icc-bcm-voter.c: a BCM command is commit, valid, the average and the peak, 14 bits each,
 * in the BCM's units; the BCM takes the highest of its levels the vote reaches), and the memory kept
 * on for this processor (ACV, bit 3, which the boot loader's firmware had set already, the same).
 * All cores together got 12.4 GB/s writing without it (membench=2: what one core gets alone), 14.8
 * with it; frames over 16.7 ms 28% instead of 34-36%. ddr_vote=N: N instead of the most (16383).
 * When the kernel goes back to the loader (hakios_ddr_quiesce(), on every way back, a panic's too)
 * the vote goes down to ddr_rest=N (default 1024). What the firmware had voted cannot be read back,
 * but what the cores get from memory can be measured (membench=2, writing): with any vote from 4
 * to 4096 12.0 to 12.4 GB/s, as before the first vote (12.4); with the most, 15.4; with none at all
 * ("no request", valid clear: what Linux sends for nothing) 0.2 -- the memory at its floor, and the
 * loader's USB transfers at 8 MB/s instead of 30. So the firmware had a vote of its own in our name,
 * of that middle range, and one from the middle of it is left.
 */
#define BCM_COMMIT              (1u << 30)
#define BCM_VALID               (1u << 29)
#define BCM_VOTE(x, y)          (BCM_COMMIT | BCM_VALID | ((uint32_t)(x) & 0x3fff) << 14 | ((uint32_t)(y) & 0x3fff))
#define DRV_REG(reg)            (ddr_rsc + RSC_TCS_OFFSET + (reg))
#define TCS_REG(reg)            (ddr_rsc + RSC_TCS(ddr_tcs, (reg)))
#define BCM_ACV_APPS            8
#define DDR_REST                1024            /* the vote left for the loader (ddr_rest=N); see hakios_ddr_quiesce() */

static vm_offset_t ddr_rsc;
static uint32_t ddr_mc0, ddr_sh0, ddr_acv, ddr_tcs;
static uint32_t ddr_active_vote = 0x3fff;
static uint32_t ddr_idle_vote = 4096;
static uint32_t ddr_idle_enabled = 1;
static bool ddr_voted;
static volatile bool ddr_in_idle;
static volatile uint64_t ddr_boost_until;
static LCK_GRP_DECLARE(ddr_lck_grp, "hakios-ddr");
static LCK_MTX_DECLARE(ddr_lock, &ddr_lck_grp);
static thread_call_t ddr_idle_call;
static thread_call_t ddr_wake_call;

static uint32_t
cmd_db_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(cmd_db_phys(), CMD_DB_SIZE);
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

/* Up to three writes through active TCS, and the wait until RPMh has done them (as drivers/input/hakios.goodix.c) */
static bool
ddr_rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_bit = 1u << ddr_tcs;
	uint32_t irq_enable = *(volatile uint32_t *)DRV_REG(0x00);
	bool done = false;

	for (int i = 0; (*(volatile uint32_t *)TCS_REG(TCS_STATUS) & 1) == 0; i++) {
		if (i > 2000) {
			tell("ddr: RPMh: active TCS %u stays busy (RSC v%u)\n", ddr_tcs, ddr_rsc_v3 ? 3u : 2u);
			return false;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) &= ~(1u << 16);
	*(volatile uint32_t *)DRV_REG(0x08) = irq_bit;
	for (unsigned i = 0; i < count; i++) {
		*(volatile uint32_t *)TCS_REG(TCS_CMD_MSGID(i)) = 0x10008 | 0x100;      /* a 4-byte write, with a response */
		*(volatile uint32_t *)TCS_REG(TCS_CMD_ADDR(i)) = address[i];
		*(volatile uint32_t *)TCS_REG(TCS_CMD_DATA(i)) = data[i];
	}
	*(volatile uint32_t *)TCS_REG(TCS_WAIT_FOR_COMPLETION) = (1u << count) - 1;
	*(volatile uint32_t *)TCS_REG(TCS_CMD_ENABLE) = (1u << count) - 1;
	*(volatile uint32_t *)DRV_REG(0x00) = irq_enable | irq_bit;
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) = 1u << 16;
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) = 1u << 16 | 1u << 24;
	for (int i = 0; i < 2000 && !done; i++) {
		done = (*(volatile uint32_t *)DRV_REG(0x04) & irq_bit) != 0;
		if (!done) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(TCS_CONTROL) &= ~(1u << 16);
	*(volatile uint32_t *)TCS_REG(TCS_CMD_ENABLE) = 0;
	*(volatile uint32_t *)TCS_REG(TCS_WAIT_FOR_COMPLETION) = 0;
	*(volatile uint32_t *)DRV_REG(0x08) = irq_bit;
	*(volatile uint32_t *)DRV_REG(0x00) = irq_enable;
	if (!done) {
		tell("ddr: RPMh: no answer to the vote (TCS %u, RSC v%u)\n", ddr_tcs, ddr_rsc_v3 ? 3u : 2u);
	}
	return done;
}

static bool
ddr_vote(uint32_t vote)
{
	uint32_t address[3] = { ddr_mc0, ddr_sh0, ddr_acv };
	uint32_t data[3] = { BCM_VOTE(vote, vote), BCM_VOTE(vote, vote), BCM_VOTE(0, BCM_ACV_APPS) };

	return ddr_rpmh_write(address, data, 3);
}

static void
ddr_idle_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	if (!ddr_voted || ddr_idle_enabled == 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t until = __atomic_load_n(&ddr_boost_until, __ATOMIC_ACQUIRE);
	bool gpu_idle = (hakios_adreno_is_idle != NULL) ? hakios_adreno_is_idle() : false;
	lck_mtx_lock(&ddr_lock);
	if (ddr_voted && now >= until && gpu_idle) {
		if (!__atomic_load_n(&ddr_in_idle, __ATOMIC_ACQUIRE)) {
			if (ddr_vote(ddr_idle_vote)) {
				__atomic_store_n(&ddr_in_idle, true, __ATOMIC_RELEASE);
			}
		}
	}
	lck_mtx_unlock(&ddr_lock);
	if (ddr_voted && ddr_idle_call != NULL) {
		uint64_t deadline;
		clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(ddr_idle_call, deadline);
	}
}

static void
ddr_wake_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	if (!ddr_voted) {
		return;
	}
	lck_mtx_lock(&ddr_lock);
	if (ddr_voted && __atomic_load_n(&ddr_in_idle, __ATOMIC_ACQUIRE)) {
		if (ddr_vote(ddr_active_vote)) {
			__atomic_store_n(&ddr_in_idle, false, __ATOMIC_RELEASE);
		}
	}
	lck_mtx_unlock(&ddr_lock);
}

static void
ddr_raise(void)
{
	uint32_t vote = 0x3fff;

	PE_parse_boot_argn("ddr_vote", &vote, sizeof(vote));
	ddr_mc0 = cmd_db_address("MC0");
	ddr_sh0 = cmd_db_address("SH0");
	ddr_acv = cmd_db_address("ACV");
	if (ddr_mc0 == 0 || ddr_sh0 == 0 || ddr_acv == 0 || vote == 0 || vote > 0x3fff) {
		tell("ddr: no vote (MC0 %#x, SH0 %#x, ACV %#x, vote %u)\n", ddr_mc0, ddr_sh0, ddr_acv, vote);
		return;
	}
	uint32_t forced_tcs = 0;
	bool has_forced_tcs = PE_parse_boot_argn("ddr_tcs", &forced_tcs, sizeof(forced_tcs));
	ddr_tcs = has_forced_tcs ? forced_tcs : rsc_active_tcs();
	ddr_rsc = ml_io_map(rsc_phys(), RSC_SIZE);
	ddr_rsc_v3 = ((*(volatile uint32_t *)(ddr_rsc + RSC_DRV_ID) >> 16) & 0xff) >= 3;
	ddr_voted = ddr_vote(vote);
	if (!ddr_voted && !has_forced_tcs && is_sm8735()) {
		/* SM8735 apps_rsc drv-2 has 3 ACTIVE_TCS (0, 1, 2) per qcom,tcs-config = <2 3 ...>. */
		for (uint32_t t = 1; t < 3 && !ddr_voted; t++) {
			ddr_tcs = t;
			ddr_voted = ddr_vote(vote);
		}
	}
	ddr_active_vote = vote;
	PE_parse_boot_argn("ddr_idle", &ddr_idle_enabled, sizeof(ddr_idle_enabled));
	PE_parse_boot_argn("ddr_idle_vote", &ddr_idle_vote, sizeof(ddr_idle_vote));
	if (ddr_idle_vote > ddr_active_vote) ddr_idle_vote = ddr_active_vote;
	tell("ddr: memory bandwidth vote %u on MC0 (%#x) and SH0 (%#x) [RSC v%u TCS %u, idle=%u/%u]%s\n", vote, ddr_mc0, ddr_sh0,
	    ddr_rsc_v3 ? 3u : 2u, ddr_tcs, ddr_idle_enabled, ddr_idle_vote, ddr_voted ? "" : ": FAILED");
	if (ddr_voted && ddr_idle_enabled != 0 && ddr_idle_vote < ddr_active_vote) {
		if (ddr_idle_call == NULL) {
			ddr_idle_call = thread_call_allocate(ddr_idle_tick, NULL);
		}
		if (ddr_wake_call == NULL) {
			ddr_wake_call = thread_call_allocate(ddr_wake_tick, NULL);
		}
		if (ddr_idle_call != NULL) {
			uint64_t deadline;
			clock_interval_to_deadline(2000, NSEC_PER_MSEC, &deadline);
			thread_call_enter_delayed(ddr_idle_call, deadline);
		}
	}
}

void
hakios_cpufreq_touch_boost(void)
{
	uint64_t now = mach_absolute_time();
	if (epss_gov_on) {
		uint64_t chold = 0;
		nanoseconds_to_absolutetime(120ULL * NSEC_PER_MSEC, &chold);
		__atomic_store_n(&cpu_boost_until, now + chold, __ATOMIC_RELEASE);
		for (uint32_t d = 1; d < 4; d++) {
			if (d == 2) {
				continue; /* Keep Prime X4 cool during UI touches; A720 handles UI */
			}
			if (epss_saved_base[d] != 0) {
				uint32_t cap = epss_domain_cap_row(d);
				if (epss_cur_row[d] < cap) {
					*(volatile uint32_t *)(epss_saved_base[d] + EPSS_PERF_STATE) = cap;
					epss_cur_row[d] = cap;
				}
			}
		}
	}
	if (!ddr_voted || ddr_idle_enabled == 0) {
		return;
	}
	uint64_t hold = 0;
	nanoseconds_to_absolutetime(450ULL * NSEC_PER_MSEC, &hold);
	__atomic_store_n(&ddr_boost_until, now + hold, __ATOMIC_RELEASE);
	if (__atomic_load_n(&ddr_in_idle, __ATOMIC_ACQUIRE) && ddr_wake_call != NULL) {
		thread_call_enter(ddr_wake_call);
	}
}

/* On the way back to the loader (osfmk/arm64/loader_return.c: loader_return(), whatever the reason; the other processors are stopped) */
void hakios_ddr_quiesce(void);

void
hakios_ddr_quiesce(void)
{
	uint32_t address[2] = { ddr_mc0, ddr_sh0 };
	uint32_t rest = DDR_REST, data[2];
	bool done;

	if (!ddr_voted) {
		return;
	}
	ddr_voted = false;
	PE_parse_boot_argn("ddr_rest", &rest, sizeof(rest));
	rest = MIN(rest, 0x3fff);
	data[0] = data[1] = rest != 0 ? BCM_VOTE(rest, rest) : BCM_COMMIT;     /* 0: no request */
	done = ddr_rpmh_write(address, data, 2);
	tell("ddr: memory bandwidth vote %u for the loader: %s\n", rest, done ? "done" : "FAILED");
}

void
hakios_cpufreq_init(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t enabled = 0, membench = 0, cores[EPSS_MAX_DOMAINS] = { 0 }, before, here;
	uint32_t domains = epss_domain_count();

	load_start();
	enabled = 2;
	bool ddr_explicit = PE_parse_boot_argn("ddr", &enabled, sizeof(enabled));
	if (enabled == 1) {
		ddr_look();
		ddr_slots();
	} else if (enabled == 2 && (cpufreq_wanted() || ddr_explicit)) {
		ddr_raise();
	}
	enabled = 0;
	if (!PE_parse_boot_argn("cpufreq", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		cores[domain_of(topology->cpus[i].phys_id)]++;
	}
	/* (whichever core this thread happens to be on, and stays on or not: it only goes to the log) */
	here = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	before = loop_speed();
	uint32_t skip_prime = 0;
	PE_parse_boot_argn("cpufreq_skip_prime", &skip_prime, sizeof(skip_prime));
	bool dry_run = (enabled == 2);
	for (uint32_t domain = 0; domain < domains; domain++) {
		if (cores[domain] != 0) {
			if (skip_prime && is_sm8735() && domain == 2) {
				tell("cpufreq: group %u (%u cores): skipped (cpufreq_skip_prime=1)\n", domain, cores[domain]);
				continue;
			}
			raise_domain(domain, cores[domain], dry_run);
		}
	}
	printf("cpufreq: on core %u a loop ran at %u, now at %u\n", here, before, loop_speed());
	if (!dry_run && epss_saved_base[2] != 0) {
		epss_prime_retry_call = thread_call_allocate(epss_prime_retry, NULL);
		if (epss_prime_retry_call != NULL) {
			uint64_t dl;
			clock_interval_to_deadline(4000, NSEC_PER_MSEC, &dl);
			thread_call_enter_delayed(epss_prime_retry_call, dl);
		}
	}
	PE_parse_boot_argn("cpufreq_gov", &epss_gov_on, sizeof(epss_gov_on));
	PE_parse_boot_argn("cpufreq_main_min_mhz", &epss_gov_main_min_mhz, sizeof(epss_gov_main_min_mhz));
	PE_parse_boot_argn("cpufreq_prime_min_mhz", &epss_gov_prime_min_mhz, sizeof(epss_gov_prime_min_mhz));
	if (!dry_run && epss_gov_on) {
		thread_t gthread = THREAD_NULL;
		if (kernel_thread_start(epss_gov_thread, NULL, &gthread) == KERN_SUCCESS) {
			thread_set_thread_name(gthread, "cpufreq epss governor");
			thread_deallocate(gthread);
		}
	}
	/* membench has its own variable: when the boot-arg is absent, the cpufreq value (2 means on) must not start the benchmark */
	PE_parse_boot_argn("membench", &membench, sizeof(membench));
	if (membench == 1) {
		memory_bench();
	} else if (membench == 2) {
		thread_t thread;

		if (kernel_thread_start(bench_all, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
