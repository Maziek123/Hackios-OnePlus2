/*
 * Copyright (c) 2007-2021 Apple Inc. All rights reserved.
 * Copyright (c) 2000-2006 Apple Computer, Inc. All rights reserved.
 */
#include <pexpert/pexpert.h>
#include <pexpert/boot.h>
#include <pexpert/protos.h>
#include <pexpert/device_tree.h>

#if defined(__arm__)
#include <pexpert/arm/board_config.h>
#elif defined(__arm64__)
#include <pexpert/arm64/board_config.h>
#endif

#include <kern/clock.h>
#include <machine/machine_routines.h>
#if DEVELOPMENT || DEBUG
#include <kern/simple_lock.h>
#include <kern/cpu_number.h>
#endif

#define PANIC_TRACE_LOG 1
#define panic_trace_error(msg, args...) { if (panic_trace_debug == 1) kprintf("panic_trace: " msg "\n", ##args); else if (panic_trace_debug == 2) printf("panic_trace: " msg "\n", ##args); }
#if PANIC_TRACE_LOG
#define panic_trace_log(msg, args...) { if (panic_trace_debug) panic_trace_error(msg, ##args); }
#else
#define panic_trace_log(msg, args...)
#endif /* PANIC_TRACE_LOG */


/* Local declarations */
void pe_identify_machine(boot_args * bootArgs);

/* External declarations */
extern void clean_mmu_dcache(void);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);

static char    *gPESoCDeviceType;
static char     gPESoCDeviceTypeBuffer[SOC_DEVICE_TYPE_BUFFER_SIZE];
static vm_offset_t gPESoCBasePhys;

static uint32_t pe_arm_init_timer(void *args);

#if DEVELOPMENT || DEBUG
decl_simple_lock_data(, panic_hook_lock);
#endif
/*
 * pe_identify_machine:
 *
 * Sets up platform parameters. Returns:    nothing
 */
void
pe_identify_machine(boot_args * bootArgs)
{
	OpaqueDTEntryIterator iter;
	DTEntry         cpus, cpu;
	void const     *value;
	unsigned int    size;
	int             err;

	(void)bootArgs;

	if (pe_arm_get_soc_base_phys() == 0) {
		return;
	}

	/* Clear the gPEClockFrequencyInfo struct */
	bzero((void *)&gPEClockFrequencyInfo, sizeof(clock_frequency_info_t));

	/* Start with default values. */
	gPEClockFrequencyInfo.timebase_frequency_hz = 24000000;
	gPEClockFrequencyInfo.bus_clock_rate_hz = 100000000;
	gPEClockFrequencyInfo.cpu_clock_rate_hz = 400000000;

	err = SecureDTLookupEntry(NULL, "/cpus", &cpus);
	assert(err == kSuccess);

	err = SecureDTInitEntryIterator(cpus, &iter);
	assert(err == kSuccess);

	while (kSuccess == SecureDTIterateEntries(&iter, &cpu)) {
		if ((kSuccess != SecureDTGetProperty(cpu, "state", &value, &size)) ||
		    (strncmp((char const *)value, "running", size) != 0)) {
			continue;
		}

		/* Find the time base frequency first. */
		if (SecureDTGetProperty(cpu, "timebase-frequency", &value, &size) == kSuccess) {
			/*
			 * timebase_frequency_hz is only 32 bits, and
			 * the device tree should never provide 64
			 * bits so this if should never be taken.
			 */
			if (size == 8) {
				gPEClockFrequencyInfo.timebase_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.timebase_frequency_hz = *(uint32_t const *)value;
			}
		}
		gPEClockFrequencyInfo.dec_clock_rate_hz = gPEClockFrequencyInfo.timebase_frequency_hz;

		/* Find the bus frequency next. */
		if (SecureDTGetProperty(cpu, "bus-frequency", &value, &size) == kSuccess) {
			if (size == 8) {
				gPEClockFrequencyInfo.bus_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.bus_frequency_hz = *(uint32_t const *)value;
			}
		}
		gPEClockFrequencyInfo.bus_frequency_min_hz = gPEClockFrequencyInfo.bus_frequency_hz;
		gPEClockFrequencyInfo.bus_frequency_max_hz = gPEClockFrequencyInfo.bus_frequency_hz;

		if (gPEClockFrequencyInfo.bus_frequency_hz < 0x100000000ULL) {
			gPEClockFrequencyInfo.bus_clock_rate_hz = gPEClockFrequencyInfo.bus_frequency_hz;
		} else {
			gPEClockFrequencyInfo.bus_clock_rate_hz = 0xFFFFFFFF;
		}

		/* Find the memory frequency next. */
		if (SecureDTGetProperty(cpu, "memory-frequency", &value, &size) == kSuccess) {
			if (size == 8) {
				gPEClockFrequencyInfo.mem_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.mem_frequency_hz = *(uint32_t const *)value;
			}
		}
		gPEClockFrequencyInfo.mem_frequency_min_hz = gPEClockFrequencyInfo.mem_frequency_hz;
		gPEClockFrequencyInfo.mem_frequency_max_hz = gPEClockFrequencyInfo.mem_frequency_hz;

		/* Find the peripheral frequency next. */
		if (SecureDTGetProperty(cpu, "peripheral-frequency", &value, &size) == kSuccess) {
			if (size == 8) {
				gPEClockFrequencyInfo.prf_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.prf_frequency_hz = *(uint32_t const *)value;
			}
		}
		gPEClockFrequencyInfo.prf_frequency_min_hz = gPEClockFrequencyInfo.prf_frequency_hz;
		gPEClockFrequencyInfo.prf_frequency_max_hz = gPEClockFrequencyInfo.prf_frequency_hz;

		/* Find the fixed frequency next. */
		if (SecureDTGetProperty(cpu, "fixed-frequency", &value, &size) == kSuccess) {
			if (size == 8) {
				gPEClockFrequencyInfo.fix_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.fix_frequency_hz = *(uint32_t const *)value;
			}
		}
		/* Find the cpu frequency last. */
		if (SecureDTGetProperty(cpu, "clock-frequency", &value, &size) == kSuccess) {
			if (size == 8) {
				gPEClockFrequencyInfo.cpu_frequency_hz = *(uint64_t const *)value;
			} else {
				gPEClockFrequencyInfo.cpu_frequency_hz = *(uint32_t const *)value;
			}
		}
		gPEClockFrequencyInfo.cpu_frequency_min_hz = gPEClockFrequencyInfo.cpu_frequency_hz;
		gPEClockFrequencyInfo.cpu_frequency_max_hz = gPEClockFrequencyInfo.cpu_frequency_hz;

		if (gPEClockFrequencyInfo.cpu_frequency_hz < 0x100000000ULL) {
			gPEClockFrequencyInfo.cpu_clock_rate_hz = gPEClockFrequencyInfo.cpu_frequency_hz;
		} else {
			gPEClockFrequencyInfo.cpu_clock_rate_hz = 0xFFFFFFFF;
		}
	}

	/* Set the num / den pairs form the hz values. */
	gPEClockFrequencyInfo.bus_clock_rate_num = gPEClockFrequencyInfo.bus_clock_rate_hz;
	gPEClockFrequencyInfo.bus_clock_rate_den = 1;

	gPEClockFrequencyInfo.bus_to_cpu_rate_num =
	    (2 * gPEClockFrequencyInfo.cpu_clock_rate_hz) / gPEClockFrequencyInfo.bus_clock_rate_hz;
	gPEClockFrequencyInfo.bus_to_cpu_rate_den = 2;

	gPEClockFrequencyInfo.bus_to_dec_rate_num = 1;
	gPEClockFrequencyInfo.bus_to_dec_rate_den =
	    gPEClockFrequencyInfo.bus_clock_rate_hz / gPEClockFrequencyInfo.dec_clock_rate_hz;
}

vm_offset_t
pe_arm_get_soc_base_phys(void)
{
	DTEntry         entryP;
	uintptr_t const *ranges_prop;
	uint32_t        prop_size;
	char const      *tmpStr;

	if (SecureDTFindEntry("name", "arm-io", &entryP) == kSuccess) {
		if (gPESoCDeviceType == 0) {
			SecureDTGetProperty(entryP, "device_type", (void const **)&tmpStr, &prop_size);
			strlcpy(gPESoCDeviceTypeBuffer, tmpStr, SOC_DEVICE_TYPE_BUFFER_SIZE);
			gPESoCDeviceType = gPESoCDeviceTypeBuffer;

			SecureDTGetProperty(entryP, "ranges", (void const **)&ranges_prop, &prop_size);
			gPESoCBasePhys = *(ranges_prop + 1);
		}
		return gPESoCBasePhys;
	}
	return 0;
}

extern void     fleh_fiq_generic(void);

#if defined(ARM_BOARD_CLASS_T8002)
extern void     fleh_fiq_t8002(void);
extern uint32_t t8002_get_decrementer(void);
extern void     t8002_set_decrementer(uint32_t);
static struct tbd_ops    t8002_funcs = {&fleh_fiq_t8002, &t8002_get_decrementer, &t8002_set_decrementer};
#endif /* defined(ARM_BOARD_CLASS_T8002) */

#if defined(ARM_BOARD_CLASS_MSM8994)
/*
 * OnePlus 2 (ported from the iOS 12 kernel): GICv2 + ARM generic virtual
 * timer, the op2_deadline software watchdog, and early maps of the
 * restart-reason IMEM, PS_HOLD and the watchdog for msm8994_panic_reset().
 */
vm_offset_t op2_gic_dist_base = 0;
vm_offset_t op2_gic_cpu_base = 0;
uint32_t    op2_vtimer_intid = 20;
volatile uint32_t *op2_imem_reg = NULL;
volatile uint32_t *op2_ps_hold_reg = NULL;
volatile uint32_t *op2_wdt_reg = NULL;

static uint64_t op2_start_cycles = 0;
static uint32_t op2_deadline_sec = 0;
static boolean_t op2_deadline_parsed = FALSE;

/*
 * Dumps printed before the deadline panic. The real ones come with the
 * parts that own the data (exit/spawn rings, eMMC, framebuffer, CPUs); until
 * those parts are ported to this kernel, these empty weak versions stand in
 * (a normal definition elsewhere replaces them at link time).
 */
void op2_dump_exit_ring(void);
void op2_dump_all_threads(void);   /* osfmk/arm64/machine_routines.c */
void op2_dump_spawn_ring(void);
void op2_emmc_dump_stats(void);
void op2_fb_dump_stats(void);
void op2_cpu_dump_status(void);
__attribute__((weak)) void op2_dump_exit_ring(void) { }
__attribute__((weak)) void op2_dump_spawn_ring(void) { }
__attribute__((weak)) void op2_emmc_dump_stats(void) { }
__attribute__((weak)) void op2_fb_dump_stats(void) { }
__attribute__((weak)) void op2_cpu_dump_status(void) { }

void
op2_vtimer_set_decrementer(uint32_t dec_value)
{
	__asm__ volatile ("msr CNTV_TVAL_EL0, %0" : : "r"((uint64_t)dec_value));

	if (!op2_deadline_parsed) {
		op2_deadline_parsed = TRUE;
		PE_parse_boot_argn("op2_deadline", &op2_deadline_sec, sizeof(op2_deadline_sec));
		if (op2_deadline_sec > 0) {
			__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(op2_start_cycles));
			kprintf("OP2: software timer deadline armed for %u seconds (start_cycle=0x%llx)\n",
			    op2_deadline_sec, op2_start_cycles);
		}
	}
	uint64_t tpidr = 0;
	__asm__ volatile ("mrs %0, TPIDR_EL1" : "=r"(tpidr));
	/* TPIDR 0 on a not-yet-attached AP: cpu_number() would deref NULL
	 * (B19 lesson). Only cpu0 ever has a zero cpu number anyway. */
	if (op2_deadline_sec > 0 && tpidr != 0 && cpu_number() == 0) {
		uint64_t now, freq;
		__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(now));
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(freq));
		if (now > op2_start_cycles && (now - op2_start_cycles) > (freq * (uint64_t)op2_deadline_sec)) {
			op2_dump_exit_ring();
			op2_dump_spawn_ring();
			op2_emmc_dump_stats();
			op2_fb_dump_stats();
			op2_cpu_dump_status();
			op2_dump_all_threads();
			panic("OP2: software timer deadline exceeded (%u s); resetting\n", op2_deadline_sec);
		}
	}
}

/*
 * Seconds since op2_deadline was armed (the kernel's start), by the clock the reset uses. mach_absolute_time() runs from
 * power-on, so it also holds the time spent in the bootloader and the boot menu. Without a deadline: from power-on.
 */
uint64_t op2_kernel_secs(void);
uint64_t
op2_kernel_secs(void)
{
	uint64_t now;
	__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(now));
	return (now > op2_start_cycles ? now - op2_start_cycles : 0) / 19200000ULL;
}

uint32_t
op2_vtimer_get_decrementer(void)
{
	uint64_t val;
	__asm__ volatile ("mrs %0, CNTV_TVAL_EL0" : "=r"(val));
	return (uint32_t)val;
}

void
op2_vtimer_enable(void)
{
	uint64_t cntv_ctl = 1; /* ENABLE = 1, IMASK = 0 */
	__asm__ volatile ("msr CNTV_CTL_EL0, %0" : : "r"(cntv_ctl));
}

static struct tbd_ops msm8994_funcs = {
	.tbd_fiq_handler     = NULL,
	.tbd_get_decrementer = &op2_vtimer_get_decrementer,
	.tbd_set_decrementer = &op2_vtimer_set_decrementer,
};
#endif /* defined(ARM_BOARD_CLASS_MSM8994) */

vm_offset_t     gPicBase;
vm_offset_t     gTimerBase;
vm_offset_t     gSocPhys;

#if DEVELOPMENT || DEBUG
// This block contains the panic trace implementation
TUNABLE_WRITEABLE(panic_trace_t, panic_trace, "panic_trace", 0);
TUNABLE_WRITEABLE(boolean_t, panic_trace_debug, "panic_trace_debug", 0);
TUNABLE_WRITEABLE(uint64_t, panic_trace_core_cfg, "panic_trace_core_cfg", 0);
TUNABLE_WRITEABLE(uint64_t, panic_trace_ctl, "panic_trace_ctl", 0);
TUNABLE_WRITEABLE(uint64_t, panic_trace_pwr_state_ignore, "panic_trace_pwr_state_ignore", 0);
TUNABLE_WRITEABLE(boolean_t, panic_trace_experimental_hid, "panic_trace_experimental_hid", 0);
TUNABLE(unsigned int, bootarg_stop_clocks, "stop_clocks", 0);
extern unsigned int wfi;

// The command buffer contains the converted commands from the device tree for commanding cpu_halt, enable_trace, etc.
#define DEBUG_COMMAND_BUFFER_SIZE 256
typedef struct command_buffer_element {
	uintptr_t address;
	uintptr_t address_pa;
	uintptr_t value;
	union cpu_selector {
		uint16_t mask;
		struct cpu_range {
			uint8_t min_cpu;
			uint8_t max_cpu;
		} range;
	} destination_cpu_selector;
	uint16_t delay_us;
	bool cpu_selector_is_range;
	bool is_32bit;
} command_buffer_element_t;

#define CPU_SELECTOR_SHIFT              (16)
#define CPU_SELECTOR_MASK               (0xFFFF << CPU_SELECTOR_SHIFT)
#define REGISTER_OFFSET_MASK            ((1 << CPU_SELECTOR_SHIFT) - 1)
#define REGISTER_OFFSET(register_prop)  (register_prop & REGISTER_OFFSET_MASK)
#define CPU_SELECTOR(register_offset)   ((register_offset & CPU_SELECTOR_MASK) >> CPU_SELECTOR_SHIFT) // Upper 16bits holds the cpu selector
#define MAX_WINDOW_SIZE                 0xFFFF
#define DELAY_SHIFT                     (32)
#define DELAY_MASK                      (0xFFFFULL << DELAY_SHIFT)
#define DELAY_US(register_offset)       ((register_offset & DELAY_MASK) >> DELAY_SHIFT)
#define CPU_SELECTOR_ISRANGE_MASK       (1ULL << 62)
#define REGISTER_32BIT_MASK             (1ULL << 63)
#define ALL_CPUS                        0x0000
#define RESET_VIRTUAL_ADDRESS_WINDOW    0xFFFFFFFF

#define REGISTER_IS_32BIT(register_offset)      ((register_offset & REGISTER_32BIT_MASK) != 0)
#define REGISTER_SIZE(register_offset)          (REGISTER_IS_32BIT(register_offset) ? sizeof(uint32_t) : sizeof(uintptr_t))
#define CPU_SELECTOR_IS_RANGE(register_offset)  ((register_offset & CPU_SELECTOR_ISRANGE_MASK) != 0)
#define CPU_SELECTOR_MIN_CPU(register_offset)   ((CPU_SELECTOR(register_offset) & 0xff00) >> 8)
#define CPU_SELECTOR_MAX_CPU(register_offset)   (CPU_SELECTOR(register_offset) & 0x00ff)

// Record which CPU is currently running one of our debug commands, so we can trap panic reentrancy to PE_arm_debug_panic_hook.
static int running_debug_command_on_cpu_number = -1;

// Determine whether the current debug command is intended for this CPU.
static inline bool
is_running_cpu_selected(command_buffer_element_t *command)
{
	assert(running_debug_command_on_cpu_number >= 0);
	if (command->cpu_selector_is_range) {
		return running_debug_command_on_cpu_number >= command->destination_cpu_selector.range.min_cpu
		       && running_debug_command_on_cpu_number <= command->destination_cpu_selector.range.max_cpu;
	} else if (command->destination_cpu_selector.mask == ALL_CPUS) {
		return true;
	} else {
		return !!(command->destination_cpu_selector.mask & (1 << running_debug_command_on_cpu_number));
	}
}


// Pointers into debug_command_buffer for each operation. Assumes runtime will init them to zero.
static command_buffer_element_t *cpu_halt;
static command_buffer_element_t *enable_trace;
static command_buffer_element_t *enable_alt_trace;
static command_buffer_element_t *trace_halt;
static command_buffer_element_t *enable_stop_clocks;
static command_buffer_element_t *stop_clocks;


static void
pe_init_debug_command(DTEntry entryP, command_buffer_element_t **command_buffer, const char* entry_name)
{
	// statically allocate to prevent needing alloc at runtime
	static command_buffer_element_t debug_command_buffer[DEBUG_COMMAND_BUFFER_SIZE];
	static command_buffer_element_t *next_command_buffer_entry = debug_command_buffer;

	// record this pointer but don't assign it to *command_buffer yet, in case we panic while half-initialized
	command_buffer_element_t *command_starting_index = next_command_buffer_entry;

	uintptr_t const *reg_prop;
	uint32_t        prop_size, reg_window_size = 0;
	uintptr_t       base_address_pa = 0, debug_reg_window = 0;

	if (command_buffer == 0) {
		panic_trace_log("%s: %s: no hook to assign this command to\n", __func__, entry_name);
		return;
	}

	if (SecureDTGetProperty(entryP, entry_name, (void const **)&reg_prop, &prop_size) != kSuccess) {
		panic("%s: %s: failed to read property from device tree", __func__, entry_name);
	}

	if (prop_size % (2 * sizeof(*reg_prop))) {
		panic("%s: %s: property size %u bytes is not a multiple of %lu",
		    __func__, entry_name, prop_size, 2 * sizeof(*reg_prop));
	}

	// convert to real virt addresses and stuff commands into debug_command_buffer
	for (; prop_size; reg_prop += 2, prop_size -= 2 * sizeof(*reg_prop)) {
		if (*reg_prop == RESET_VIRTUAL_ADDRESS_WINDOW) {
			debug_reg_window = 0; // Create a new window
		} else if (debug_reg_window == 0) {
			// create a window from virtual address to the specified physical address
			base_address_pa = gSocPhys + *reg_prop;
			reg_window_size = ((uint32_t)*(reg_prop + 1));
			if (reg_window_size > MAX_WINDOW_SIZE) {
				panic("%s: %s: %#x-byte window at #%lx exceeds maximum size of %#x",
				    __func__, entry_name, reg_window_size, base_address_pa, MAX_WINDOW_SIZE );
			}
			debug_reg_window = ml_io_map(base_address_pa, reg_window_size);
			assert(debug_reg_window);
			panic_trace_log("%s: %s: %#x bytes at %#lx mapped to %#lx\n",
			    __func__, entry_name, reg_window_size, base_address_pa, debug_reg_window );
		} else {
			if ((REGISTER_OFFSET(*reg_prop) + REGISTER_SIZE(*reg_prop)) > reg_window_size) {
				panic("%s: %s[%ld]: %#lx(+%lu)-byte offset from %#lx exceeds allocated size of %#x",
				    __func__, entry_name, next_command_buffer_entry - command_starting_index,
				    REGISTER_OFFSET(*reg_prop), REGISTER_SIZE(*reg_prop), base_address_pa, reg_window_size );
			}

			if (next_command_buffer_entry - debug_command_buffer >= DEBUG_COMMAND_BUFFER_SIZE - 1) {
				// can't use the very last entry, since we need it to terminate the command
				panic("%s: %s[%ld]: out of space in command buffer",
				    __func__, entry_name, next_command_buffer_entry - command_starting_index );
			}

			next_command_buffer_entry->address    = debug_reg_window + REGISTER_OFFSET(*reg_prop);
			next_command_buffer_entry->address_pa = base_address_pa  + REGISTER_OFFSET(*reg_prop);
			next_command_buffer_entry->value      = *(reg_prop + 1);
#if defined(__arm64__)
			next_command_buffer_entry->delay_us   = DELAY_US(*reg_prop);
			next_command_buffer_entry->is_32bit   = REGISTER_IS_32BIT(*reg_prop);
#else
			next_command_buffer_entry->delay_us   = 0;
			next_command_buffer_entry->is_32bit   = false;
#endif
			if ((next_command_buffer_entry->cpu_selector_is_range = CPU_SELECTOR_IS_RANGE(*reg_prop))) {
				next_command_buffer_entry->destination_cpu_selector.range.min_cpu = (uint8_t)CPU_SELECTOR_MIN_CPU(*reg_prop);
				next_command_buffer_entry->destination_cpu_selector.range.max_cpu = (uint8_t)CPU_SELECTOR_MAX_CPU(*reg_prop);
			} else {
				next_command_buffer_entry->destination_cpu_selector.mask = (uint16_t)CPU_SELECTOR(*reg_prop);
			}
			next_command_buffer_entry++;
		}
	}

	// null terminate the address field of the command to end it
	(next_command_buffer_entry++)->address = 0;

	// save pointer into table for this command
	*command_buffer = command_starting_index;
}

static void
pe_run_debug_command(command_buffer_element_t *command_buffer)
{
	// When both the CPUs panic, one will get stuck on the lock and the other CPU will be halted when the first executes the debug command
	simple_lock(&panic_hook_lock, LCK_GRP_NULL);

	running_debug_command_on_cpu_number = cpu_number();

	while (command_buffer && command_buffer->address) {
		if (is_running_cpu_selected(command_buffer)) {
			panic_trace_log("%s: cpu %d: reg write 0x%lx (VA 0x%lx):= 0x%lx",
			    __func__, running_debug_command_on_cpu_number, command_buffer->address_pa,
			    command_buffer->address, command_buffer->value);
			if (command_buffer->is_32bit) {
				*((volatile uint32_t*)(command_buffer->address)) = (uint32_t)(command_buffer->value);
			} else {
				*((volatile uintptr_t*)(command_buffer->address)) = command_buffer->value;      // register = value;
			}
			if (command_buffer->delay_us != 0) {
				uint64_t deadline;
				nanoseconds_to_absolutetime(command_buffer->delay_us * NSEC_PER_USEC, &deadline);
				deadline += ml_get_timebase();
				while (ml_get_timebase() < deadline) {
					os_compiler_barrier();
				}
			}
		}
		command_buffer++;
	}

	running_debug_command_on_cpu_number = -1;
	simple_unlock(&panic_hook_lock);
}

void
PE_arm_debug_enable_trace(void)
{
	panic_trace_log("%s enter", __FUNCTION__);
	switch (panic_trace) {
	case panic_trace_enabled:
		pe_run_debug_command(enable_trace);
		break;

	case panic_trace_alt_enabled:
		pe_run_debug_command(enable_alt_trace);
		break;

	default:
		break;
	}
	panic_trace_log("%s exit", __FUNCTION__);
}

static void
PE_arm_panic_hook(const char *str __unused)
{
	(void)str; // not used
	if (bootarg_stop_clocks) {
		pe_run_debug_command(stop_clocks);
	}
	// if panic trace is enabled
	if (panic_trace) {
		if (running_debug_command_on_cpu_number == cpu_number()) {
			// This is going to end badly if we don't trap, since we'd be panic-ing during our own code
			kprintf("## Panic Trace code caused the panic ##\n");
			return;  // allow the normal panic operation to occur.
		}

		// Stop tracing to freeze the buffer and return to normal panic processing.
		pe_run_debug_command(trace_halt);
	}
}

void (*PE_arm_debug_panic_hook)(const char *str) = PE_arm_panic_hook;

void
PE_init_cpu(void)
{
	if (bootarg_stop_clocks) {
		pe_run_debug_command(enable_stop_clocks);
	}

	pe_init_fiq();
}

#else

void(*const PE_arm_debug_panic_hook)(const char *str) = NULL;

void
PE_init_cpu(void)
{
	pe_init_fiq();
}

#endif  // DEVELOPMENT || DEBUG

void
PE_panic_hook(const char *str __unused)
{
	if (PE_arm_debug_panic_hook != NULL) {
		PE_arm_debug_panic_hook(str);
	}
}

void
pe_arm_init_debug(void *args)
{
	DTEntry         entryP;
	uintptr_t const *reg_prop;
	uint32_t        prop_size;

	if (gSocPhys == 0) {
		kprintf("pe_arm_init_debug: failed to initialize gSocPhys == 0\n");
		return;
	}

	if (SecureDTFindEntry("device_type", "cpu-debug-interface", &entryP) == kSuccess) {
		if (args != NULL) {
			if (SecureDTGetProperty(entryP, "reg", (void const **)&reg_prop, &prop_size) == kSuccess) {
				ml_init_arm_debug_interface(args, ml_io_map(gSocPhys + *reg_prop, *(reg_prop + 1)));
			}
#if DEVELOPMENT || DEBUG
			// When args != NULL, this means we're being called from arm_init on the boot CPU.
			// This controls one-time initialization of the Panic Trace infrastructure

			simple_lock_init(&panic_hook_lock, 0); //assuming single threaded mode

			if (panic_trace) {
				kprintf("pe_arm_init_debug: panic_trace=%d\n", panic_trace);

				// Prepare debug command buffers.
				pe_init_debug_command(entryP, &cpu_halt, "cpu_halt");
				pe_init_debug_command(entryP, &enable_trace, "enable_trace");
				pe_init_debug_command(entryP, &enable_alt_trace, "enable_alt_trace");
				pe_init_debug_command(entryP, &trace_halt, "trace_halt");

				// start tracing now
				PE_arm_debug_enable_trace();
			}
			if (bootarg_stop_clocks) {
				pe_init_debug_command(entryP, &enable_stop_clocks, "enable_stop_clocks");
				pe_init_debug_command(entryP, &stop_clocks, "stop_clocks");
			}
#endif
		}
	} else {
		kprintf("pe_arm_init_debug: failed to find cpu-debug-interface\n");
	}
}

static uint32_t
pe_arm_map_interrupt_controller(void)
{
	DTEntry         entryP;
	uintptr_t const *reg_prop;
	uint32_t        prop_size;
	vm_offset_t     soc_phys = 0;

	gSocPhys = pe_arm_get_soc_base_phys();

	soc_phys = gSocPhys;
	kprintf("pe_arm_map_interrupt_controller: soc_phys:  0x%lx\n", (unsigned long)soc_phys);
	if (soc_phys == 0) {
		return 0;
	}

#if defined(ARM_BOARD_CLASS_MSM8994)
	/* First, check for standard ADT /arm-io/gic */
	if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entryP) == kSuccess) {
		uint64_t const *reg64 = NULL;
		uint32_t const *vtimer_prop = NULL;
		unsigned int vtimer_size = 0;

		kprintf("pe_arm_map_interrupt_controller: found /arm-io/gic\n");
		if (SecureDTGetProperty(entryP, "reg", (void const **)&reg64, &prop_size) == kSuccess && prop_size >= 4 * sizeof(uint64_t)) {
			vm_offset_t gicd_phys = soc_phys + (vm_offset_t)reg64[0];
			vm_size_t   gicd_size = (vm_size_t)reg64[1];
			vm_offset_t gicc_phys = soc_phys + (vm_offset_t)reg64[2];
			vm_size_t   gicc_size = (vm_size_t)reg64[3];

			uint32_t vtimer_intid = 0;
			if (SecureDTGetProperty(entryP, "virtual-timer-intid", (void const **)&vtimer_prop, &vtimer_size) == kSuccess && vtimer_size == sizeof(uint32_t)) {
				vtimer_intid = *vtimer_prop;
			}

			kprintf("GICv2 [ADT]: GICD PA=0x%lx (sz=0x%lx), GICC PA=0x%lx (sz=0x%lx), vtimer_intid=%u\n",
			    (unsigned long)gicd_phys, (unsigned long)gicd_size,
			    (unsigned long)gicc_phys, (unsigned long)gicc_size,
			    vtimer_intid);

			op2_vtimer_intid = vtimer_intid;
			op2_gic_dist_base = ml_io_map(gicd_phys, gicd_size);
			op2_gic_cpu_base  = ml_io_map(gicc_phys, gicc_size);
			kprintf("GICv2 [ADT]: Mapped GICD VA=0x%lx, GICC VA=0x%lx, vtimer_intid=%u\n",
			    (unsigned long)op2_gic_dist_base, (unsigned long)op2_gic_cpu_base, op2_vtimer_intid);

			if (op2_gic_dist_base != 0) {
				volatile uint32_t *gicd = (volatile uint32_t *)op2_gic_dist_base;
				uint32_t gicd_ctlr  = gicd[0];           /* 0x000: GICD_CTLR */
				uint32_t gicd_typer = gicd[1];           /* 0x004: GICD_TYPER */
				uint32_t gicd_iidr  = gicd[2];           /* 0x008: GICD_IIDR */
				uint32_t it_lines   = (gicd_typer & 0x1f);
				uint32_t max_irqs   = 32 * (it_lines + 1);
				uint32_t cpu_count  = ((gicd_typer >> 5) & 0x7) + 1;

				kprintf("GICv2 [INIT]: GICD_CTLR=0x%08x, GICD_TYPER=0x%08x (max_irqs=%u, cpus=%u), GICD_IIDR=0x%08x\n",
				    gicd_ctlr, gicd_typer, max_irqs, cpu_count, gicd_iidr);
			}

			if (op2_gic_cpu_base != 0) {
				volatile uint32_t *gicc = (volatile uint32_t *)op2_gic_cpu_base;
				uint32_t gicc_ctlr = gicc[0];             /* 0x000: GICC_CTLR */
				uint32_t gicc_pmr  = gicc[1];             /* 0x004: GICC_PMR */
				uint32_t gicc_iidr = gicc[0x0fc / 4];     /* 0x0fc: GICC_IIDR */
				kprintf("GICv2 [INIT]: GICC_CTLR=0x%08x, GICC_PMR=0x%08x, GICC_IIDR=0x%08x\n",
				    gicc_ctlr, gicc_pmr, gicc_iidr);
			}

			DTEntry uart_entry;
			if (SecureDTFindEntry("name", "uart0", &uart_entry) != kSuccess) {
				op2_imem_reg = (volatile uint32_t *)ml_io_map(0xfe87f000, 0x1000);
				op2_ps_hold_reg = (volatile uint32_t *)ml_io_map(0xfc4ab000, 0x1000);
				op2_wdt_reg = (volatile uint32_t *)ml_io_map(0xf9017000, 0x1000);
				kprintf("OP2: early mapped IMEM=0x%lx, PS_HOLD=0x%lx, WDT=0x%lx\n",
				    (unsigned long)(uintptr_t)op2_imem_reg,
				    (unsigned long)(uintptr_t)op2_ps_hold_reg,
				    (unsigned long)(uintptr_t)op2_wdt_reg);
			}

			return 1;
		}
	}
#endif /* defined(ARM_BOARD_CLASS_MSM8994) */

	if (SecureDTFindEntry("interrupt-controller", "master", &entryP) == kSuccess) {
		kprintf("pe_arm_map_interrupt_controller: found interrupt-controller\n");
		SecureDTGetProperty(entryP, "reg", (void const **)&reg_prop, &prop_size);
		gPicBase = ml_io_map(soc_phys + *reg_prop, *(reg_prop + 1));
		kprintf("pe_arm_map_interrupt_controller: gPicBase: 0x%lx\n", (unsigned long)gPicBase);
	}
	if (gPicBase == 0) {
		kprintf("pe_arm_map_interrupt_controller: failed to find the interrupt-controller.\n");
		return 0;
	}

	if (SecureDTFindEntry("device_type", "timer", &entryP) == kSuccess) {
		kprintf("pe_arm_map_interrupt_controller: found timer\n");
		SecureDTGetProperty(entryP, "reg", (void const **)&reg_prop, &prop_size);
		gTimerBase = ml_io_map(soc_phys + *reg_prop, *(reg_prop + 1));
		kprintf("pe_arm_map_interrupt_controller: gTimerBase: 0x%lx\n", (unsigned long)gTimerBase);
	}
	if (gTimerBase == 0) {
		kprintf("pe_arm_map_interrupt_controller: failed to find the timer.\n");
		return 0;
	}

	return 1;
}

uint32_t
pe_arm_init_interrupts(void *args)
{
	kprintf("pe_arm_init_interrupts: args: %p\n", args);

	/* Set up mappings for interrupt controller and possibly timers (if they haven't been set up already) */
	if (args != NULL) {
		if (!pe_arm_map_interrupt_controller()) {
			return 0;
		}
	}

	return pe_arm_init_timer(args);
}

static uint32_t
pe_arm_init_timer(void *args)
{
	vm_offset_t     pic_base = 0;
	vm_offset_t     timer_base = 0;
	vm_offset_t     soc_phys;
	vm_offset_t     eoi_addr = 0;
	uint32_t        eoi_value = 0;
	struct tbd_ops  generic_funcs = {&fleh_fiq_generic, NULL, NULL};
	struct tbd_ops  empty_funcs __unused = {NULL, NULL, NULL};
	tbd_ops_t       tbd_funcs = &generic_funcs;

	/* The SoC headers expect to use pic_base, timer_base, etc... */
	pic_base = gPicBase;
	timer_base = gTimerBase;
	soc_phys = gSocPhys;

#if defined(ARM_BOARD_CLASS_T8002)
	if (!strcmp(gPESoCDeviceType, "t8002-io") ||
	    !strcmp(gPESoCDeviceType, "t8004-io")) {
		/* Enable the Decrementer */
		aic_write32(kAICTmrCnt, 0x7FFFFFFF);
		aic_write32(kAICTmrCfg, kAICTmrCfgEn);
		aic_write32(kAICTmrIntStat, kAICTmrIntStatPct);

		// Enable the WFE Timer
		rPMGR_EVENT_TMR_PERIOD = gPEClockFrequencyInfo.timebase_frequency_hz / USEC_PER_SEC;
		rPMGR_EVENT_TMR = rPMGR_EVENT_TMR_PERIOD;
		rPMGR_EVENT_TMR_CTL = PMGR_EVENT_TMR_CTL_EN;

		eoi_addr = pic_base;
		eoi_value = kAICTmrIntStatPct;
		tbd_funcs = &t8002_funcs;
	} else
#endif /* ARM_BOARD_CLASS_T8002 */
#if defined(ARM_BOARD_CLASS_MSM8994)
	if (!strcmp(gPESoCDeviceType, "op2-io") || !strcmp(gPESoCDeviceType, "msm8994-io")) {
		if (op2_gic_dist_base && op2_gic_cpu_base) {
			volatile uint32_t *gicd = (volatile uint32_t *)op2_gic_dist_base;
			volatile uint32_t *gicc = (volatile uint32_t *)op2_gic_cpu_base;

			/* Ensure vtimer is Group 1 (non-secure) */
			gicd[0x0080 / 4] |= (1U << op2_vtimer_intid);

			/* Set priority to 0x80 */
			volatile uint8_t *priority = (volatile uint8_t *)(op2_gic_dist_base + 0x0400);
			priority[op2_vtimer_intid] = 0x80;

			/* Enable vtimer interrupt in GIC distributor */
			gicd[0x0100 / 4] = (1U << op2_vtimer_intid);

			/* Enable distributor Group 0 and Group 1 */
			gicd[0x0000 / 4] |= 3;

			/* Configure CPU interface */
			gicc[0x0004 / 4] = 0xf0; /* PMR: unmask priority 0x80 */
			gicc[0x0008 / 4] = 0;    /* BPR: binary point 0 */
			gicc[0x0000 / 4] = 0xf;  /* CTLR: EnableGrp0, EnableGrp1, AckCtl, FIQEn */

			/* Arm and enable CNTV */
			uint32_t init_tick = (uint32_t)(gPEClockFrequencyInfo.timebase_frequency_hz / 100); /* 10ms */
			if (init_tick == 0) {
				init_tick = 192000;
			}
			op2_vtimer_set_decrementer(init_tick);
			op2_vtimer_enable();

			uint64_t cntv_ctl_rb = 0, cntv_tval_rb = 0, cntvct_rb = 0;
			__asm__ volatile ("mrs %0, CNTV_CTL_EL0" : "=r"(cntv_ctl_rb));
			__asm__ volatile ("mrs %0, CNTV_TVAL_EL0" : "=r"(cntv_tval_rb));
			__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(cntvct_rb));

			kprintf("GICv2 [TIMER]: Configured vtimer_intid=%u, enabled CNTV (init_tick=%u, ctl=0x%llx, tval=%lld, ct=%llu)\n",
			    op2_vtimer_intid, init_tick, (unsigned long long)cntv_ctl_rb, (long long)cntv_tval_rb, (unsigned long long)cntvct_rb);
			kprintf("GICv2 [TIMER]: GICD_ISENABLER0=0x%08x, GICD_ISPENDR0=0x%08x, GICC_CTLR=0x%08x, GICC_PMR=0x%08x\n",
			    gicd[0x0100 / 4], gicd[0x0200 / 4], gicc[0x0000 / 4], gicc[0x0004 / 4]);
		}
		tbd_funcs = &msm8994_funcs;
	} else
#endif /* ARM_BOARD_CLASS_MSM8994 */
#if defined(__arm64__)
	tbd_funcs = &empty_funcs;
#else
	return 0;
#endif

	if (args != NULL) {
		ml_init_timebase(args, tbd_funcs, eoi_addr, eoi_value);
	}

	return 1;
}

#if defined(ARM64_BOARD_CONFIG_MSM8994)
/*
 * OP2 (I9 D6, 2026-12-05, from main's xnu-4903): a secondary core's own (banked) GIC state: SGI 1 (cross-core
 * signals) and the virtual timer PPI as Group 1, priority 0x80, enabled; its CPU interface on; its timer armed.
 * Without it core 1 got no timer ticks and core 0's signals failed (first cpus=2 boot: "cpu_signal failed").
 * Called from arm_init_cpu (osfmk/arm/arm_init.c) on every core but the boot one. Console-free (kprintf only):
 * interrupts are off here.
 */
void op2_secondary_cpu_init(void);
extern void op2_ramoops_ap_write(const char *s);

void
op2_secondary_cpu_init(void)
{
	if (op2_gic_dist_base != 0) {
		volatile uint32_t *gicd = (volatile uint32_t *)op2_gic_dist_base;
		gicd[0x0080 / 4] |= (1U << op2_vtimer_intid) | (1U << 1);
		op2_ramoops_ap_write("APG1\n");
		volatile uint8_t *priority = (volatile uint8_t *)(op2_gic_dist_base + 0x0400);
		priority[op2_vtimer_intid] = 0x80;
		priority[1] = 0x80;
		op2_ramoops_ap_write("APG2\n");
		gicd[0x0100 / 4] |= (1U << op2_vtimer_intid) | (1U << 1);
		__asm__ volatile ("dmb sy" ::: "memory");
		op2_ramoops_ap_write("APG3\n");
	}
	if (op2_gic_cpu_base != 0) {
		volatile uint32_t *gicc = (volatile uint32_t *)op2_gic_cpu_base;
		gicc[0x0004 / 4] = 0xf0;
		gicc[0x0008 / 4] = 0;
		gicc[0x0000 / 4] = 0xf;
		__asm__ volatile ("dmb sy" ::: "memory");
		op2_ramoops_ap_write("APG4\n");
	}
	uint32_t init_tick = (uint32_t)(gPEClockFrequencyInfo.timebase_frequency_hz / 100);
	if (init_tick == 0) {
		init_tick = 192000;
	}
	op2_vtimer_set_decrementer(init_tick);
	op2_vtimer_enable();
	op2_ramoops_ap_write("APG5\n");
	kprintf("OP2: Secondary CPU %u initialized GICv2 and vtimer\n", cpu_number());
}
#endif
