// EL2 -> EL1 hand-off for the i.MX8MN Cortex-A53 cores.
//
// NXP's TF-A (BL31) enters BL33 (us) at EL2, non-secure, with the MMU and caches off. PSCI CPU_ON
// enters the other cores the same way. The app runs at EL1: these functions set up EL2 so that
// EL1 can use the GICv3 system registers, the physical timer, the FPU and the PMU, and nothing
// traps to EL2. Then the startup code erets to EL1.
//
// Both functions are leaf functions that use no stack and no memory (x0-x11 are clobbered).

.cpu cortex-a53

    .section .text.boot, "ax"

// el2_caches_off: if EL2's MMU or data cache is on, clean+invalidate the data caches by set/way,
// then turn the MMU and caches off.
//
// They are off when BL31 starts us. They are on if a debugger halted U-Boot and loaded us: then
// U-Boot's dirty lines must reach memory before we run with caches off, or we'd read stale data.
// Only core 0 calls this, before any other core runs.
    .global el2_caches_off
    .type el2_caches_off, @function
el2_caches_off:
    mrs     x0, sctlr_el2
    tbnz    x0, #0, .Lclean         // M: MMU on
    tbz     x0, #2, .Ldisable       // C: data cache on

.Lclean:
    mrs     x0, clidr_el1
    ubfx    x3, x0, #24, #3         // x3 = LoC (levels to clean)
    lsl     x3, x3, #1              // x3 = LoC * 2
    cbz     x3, .Lcleaned
    mov     x10, #0                 // x10 = level * 2 (the CSSELR/set-way level field)
.Llevel:
    add     x2, x10, x10, lsr #1    // x2 = level * 3
    lsr     x1, x0, x2
    and     x1, x1, #7              // cache type at this level
    cmp     x1, #2
    b.lt    .Lnext_level            // no data or unified cache here
    msr     csselr_el1, x10
    isb
    mrs     x1, ccsidr_el1
    and     x2, x1, #7
    add     x2, x2, #4              // x2 = log2(line length in bytes)
    ubfx    x4, x1, #3, #10         // x4 = number of ways - 1
    clz     w5, w4                  // x5 = bit position of the way field
    ubfx    x7, x1, #13, #15        // x7 = number of sets - 1
.Lset:
    mov     x9, x4
.Lway:
    lsl     x6, x9, x5
    orr     x11, x10, x6            // level | way
    lsl     x6, x7, x2
    orr     x11, x11, x6            // | set
    dc      cisw, x11
    subs    x9, x9, #1
    b.ge    .Lway
    subs    x7, x7, #1
    b.ge    .Lset
.Lnext_level:
    add     x10, x10, #2
    cmp     x3, x10
    b.gt    .Llevel
.Lcleaned:
    dsb     sy
    isb

.Ldisable:
    mrs     x0, sctlr_el2
    bic     x0, x0, #(1 << 0)       // M
    bic     x0, x0, #(1 << 2)       // C
    bic     x0, x0, #(1 << 12)      // I
    msr     sctlr_el2, x0
    isb
    ic      iallu
    tlbi    alle2
    dsb     sy
    isb
    ret
    .size el2_caches_off, . - el2_caches_off


// el2_setup_el1: configure EL2 so EL1 runs unhindered. Called on every core, at EL2.
    .global el2_setup_el1
    .type el2_setup_el1, @function
el2_setup_el1:
    // GICv3 CPU interface: use the system registers (SRE), and let EL1 access ICC_SRE_EL1 (Enable).
    // (BL31 has set ICC_SRE_EL3.Enable, which allows this.)
    mrs     x0, S3_4_C12_C9_5       // ICC_SRE_EL2
    orr     x0, x0, #0x1            // SRE
    orr     x0, x0, #0x8            // Enable
    msr     S3_4_C12_C9_5, x0
    isb

    // Generic timer: EL1 may use the physical counter and timer. No virtual offset.
    mrs     x0, cnthctl_el2
    orr     x0, x0, #0x3            // EL1PCEN | EL1PCTEN
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr

    // EL1 reads MIDR and MPIDR through these: make them the real values. (VMPIDR_EL2 resets to an
    // unknown value, and the GIC driver finds each core's redistributor by its MPIDR.)
    mrs     x0, midr_el1
    msr     vpidr_el2, x0
    mrs     x0, mpidr_el1
    msr     vmpidr_el2, x0

    // Don't trap FP/SIMD, AArch32 CP15 or the PMU to EL2. EL1 gets all the PMU event counters.
    mov     x0, #0x33ff             // CPTR_EL2: RES1 bits, TFP = 0
    msr     cptr_el2, x0
    msr     hstr_el2, xzr
    mrs     x0, pmcr_el0
    ubfx    x0, x0, #11, #5         // PMCR_EL0.N
    msr     mdcr_el2, x0            // HPMN = N, no traps

    // EL1 is AArch64. No stage 2 translation. IRQ, FIQ and SError are taken at EL1 (IMO/FMO/AMO = 0).
    mov     x0, #(1 << 31)          // HCR_EL2.RW
    msr     hcr_el2, x0

    // EL1 starts with its MMU and caches off (mmu_enable() turns them on). RES1 bits set.
    ldr     x0, =0x30d00800
    msr     sctlr_el1, x0
    isb
    ret
    .size el2_setup_el1, . - el2_setup_el1

    .ltorg
