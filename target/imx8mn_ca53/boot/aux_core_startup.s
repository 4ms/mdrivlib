// Startup for cores 1-3 of the i.MX8MN A53 cluster (based on target/stm32mp2_ca35/boot/aux_core_startup.s).
//
// Core 0 starts each one with PSCI CPU_ON (drivers/secondary_core_control.hh). BL31 enters it here
// at EL2, with its MMU and caches off and its L1 caches clean. CPU_ON's context_id arrives in x0
// and is passed on to aux_main(context_id).
//
// Requires linker symbols _cpu1_stack_end, _cpu2_stack_end, _cpu3_stack_end, and an
// extern "C" void aux_main(uint64_t context_id) in the app.

.cpu cortex-a53

    .section .text.boot, "ax"
    .global aux_main
    .global aux_core_startup
aux_core_startup:
    msr     daifset, #0xf
    mov     x19, x0                 // context_id (callee-saved across the calls below)

    // Stack for this core: MPIDR_EL1.Aff0 is the core number (1-3)
    mrs     x0, mpidr_el1
    and     x0, x0, #0xff
    cmp     x0, #1
    b.ne    1f
    ldr     x1, =_cpu1_stack_end
    b       3f
1:  cmp     x0, #2
    b.ne    2f
    ldr     x1, =_cpu2_stack_end
    b       3f
2:  ldr     x1, =_cpu3_stack_end
3:  bic     sp, x1, #0xf

    mrs     x0, CurrentEL
    ubfx    x0, x0, #2, #2
    cmp     x0, #2
    b.eq    el2_entry_aux
    cmp     x0, #1
    b.eq    el1_entry_aux
aux_unsupported_el:
    wfe
    b       aux_unsupported_el

el2_entry_aux:
    bl      el2_setup_el1
    mov     x1, sp
    msr     sp_el1, x1
    mov     x0, #0x3c5              // EL1h, D,A,I,F masked
    msr     spsr_el2, x0
    adr     x0, el1_entry_aux
    msr     elr_el2, x0
    eret

el1_entry_aux:
    ldr     x0, =vectors
    msr     vbar_el1, x0
    isb

    mrs     x1, cpacr_el1
    orr     x1, x1, #(3 << 20)      // FPEN
    msr     cpacr_el1, x1
    isb

    mrs     x0, S3_0_C12_C12_5      // ICC_SRE_EL1
    orr     x0, x0, #0x1            // SRE
    msr     S3_0_C12_C12_5, x0
    isb

    // Core 0 has built the page tables. CPUECTLR_EL1.SMPEN (cache coherency) is set by BL31.
    bl      mmu_enable

    // No __libc_init_array here: core 0 already ran the global constructors
    bl      IRQ_Initialize          // this core's redistributor and CPU interface
    msr     daifclr, #0xf

    mov     x0, x19
    bl      aux_main

aux_hang:
    wfe
    b       aux_hang

    .ltorg
