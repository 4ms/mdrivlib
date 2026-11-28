// Core 0 startup for the i.MX8MN Cortex-A53 (based on target/stm32mp2_ca35/boot/startup_ca35.s).
//
// Entered at EL2 (non-secure) from TF-A BL31 as BL33, or at EL2 from a debugger that halted U-Boot.
// Sets up EL2 (boot/el2.S) and runs the app at EL1. EL3 entry is not supported: BL31 owns EL3 and
// provides PSCI (used to start the other cores, see drivers/secondary_core_control.hh).
//
// Weak hooks (override by defining the symbol in your project):
//   early_print_el - e.g. print the current EL to a UART (called before anything else, MMU off)
//   system_init    - clock/PLL setup, called before C++ static constructors and main()
//
// Required from the app: mmu_enable (copy templates/mmu_ca53.cc), vectors (boot/vectors.S),
// IRQ_Dist_Initialize / IRQ_Initialize (boot/irq_init.c),
// and the linker symbols _stack_end/_bss_start/_bss_end (see templates/imx8mn_ca53.ld).

.cpu cortex-a53

    .weak early_print_el
early_print_el:
    ret

    .weak system_init
system_init:
    ret

    .section .text.boot, "ax"
    .global _start
    .global _Reset
_start:
_Reset:
    // Mask interrupts
    msr     daifset, #0xf

    // If EL2's MMU/caches are on (loaded by a debugger over U-Boot), flush and turn them off
    // before we touch memory
    mrs     x0, CurrentEL
    ubfx    x0, x0, #2, #2
    cmp     x0, #2
    b.ne    1f
    bl      el2_caches_off
1:
    // Set up stack (grows down from the top of the region)
    ldr     x1, =_stack_end
    bic     sp, x1, #0xf

    // Clear .bss (MMU is off, so this is Device memory: _bss_start/_bss_end must be 8-byte aligned)
    ldr     x0, =_bss_start
    ldr     x1, =_bss_end
    mov     x2, #0
bss_loop:
    cmp     x0, x1
    b.hs    bss_done
    str     x2, [x0], #8
    b       bss_loop
bss_done:

    bl      early_print_el

    mrs     x0, CurrentEL
    ubfx    x0, x0, #2, #2
    cmp     x0, #2
    b.eq    el2_entry
    cmp     x0, #1
    b.eq    el1_entry

// EL3 and EL0: not supported
unsupported_el:
    wfe
    b       unsupported_el

// EL2: set up EL2, then drop to EL1 on the same stack
el2_entry:
    bl      el2_setup_el1
    mov     x1, sp
    msr     sp_el1, x1
    mov     x0, #0x3c5              // EL1h, D,A,I,F masked
    msr     spsr_el2, x0
    adr     x0, el1_entry
    msr     elr_el2, x0
    eret

el1_entry:
    ldr     x0, =vectors
    msr     vbar_el1, x0
    isb

    // Enable FP+SIMD at EL1 and EL0
    mrs     x1, cpacr_el1
    orr     x1, x1, #(3 << 20)      // FPEN
    msr     cpacr_el1, x1
    isb

    // GICv3 CPU interface: system register access at EL1
    mrs     x0, S3_0_C12_C12_5      // ICC_SRE_EL1
    orr     x0, x0, #0x1            // SRE
    msr     S3_0_C12_C12_5, x0
    isb

    bl      mmu_enable              // MMU, D-cache, I-cache on

    bl      system_init             // clocks before C++ static constructors (which may init peripherals)
    bl      __libc_init_array

    bl      IRQ_Dist_Initialize     // GIC distributor (once, here on core 0)
    bl      IRQ_Initialize          // this core's redistributor and CPU interface
    msr     daifclr, #0xf

    bl      main

hang:
    wfe
    b       hang

    .ltorg
