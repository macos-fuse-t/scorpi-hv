/* SPDX-License-Identifier: BSD-2-Clause */
#define hv_vcpu_create test_vcpu_create
#define hv_vcpu_set_trap_debug_exceptions test_trap_debug
#define hv_vcpu_set_trap_debug_reg_accesses test_trap_debug_regs
#define hv_gic_reset test_gic_reset
#define hv_gic_set_icc_reg test_set_icc_reg
#define hv_vcpu_set_reg test_set_reg
#define hv_vcpu_set_sys_reg test_set_sys_reg
#define hv_vcpu_get_sys_reg test_get_sys_reg
#define hv_vcpu_set_simd_fp_reg test_set_simd
#define hv_vcpu_set_vtimer_mask test_set_vtimer_mask
#define hv_vcpus_exit test_vcpus_exit
#include "../src/libvmm/hvf/vmmapi.c"

int raw_stdio;
static _Atomic unsigned arrived, restored, gic_resets;
static bool fail_gic, cold_phase;
static _Atomic unsigned created, affinities;
static _Thread_local unsigned thread_cpu;
static _Thread_local bool restored_mmu;
static uint64_t sysregs[4][65536], cold_sysregs[4][65536];
static bool fail_sysreg;
static uint64_t active_priorities[4][2];

hv_return_t test_gic_reset(void)
{
    assert(atomic_load(&arrived) == 4);
    assert(atomic_load(&restored) == 0);
    atomic_fetch_add(&gic_resets, 1);
    return fail_gic ? HV_ERROR : HV_SUCCESS;
}
hv_return_t test_set_icc_reg(hv_vcpu_t cpu, hv_gic_icc_reg_t reg,
    uint64_t value)
{
    assert(!cold_phase && atomic_load(&gic_resets) == 1);
    assert(cpu >= 100 && cpu < 104 && value == 0);
    assert(reg == HV_GIC_ICC_REG_AP0R0_EL1 ||
        reg == HV_GIC_ICC_REG_AP1R0_EL1);
    active_priorities[cpu - 100][reg == HV_GIC_ICC_REG_AP1R0_EL1] = value;
    return HV_SUCCESS;
}
hv_return_t test_set_reg(hv_vcpu_t cpu, hv_reg_t reg, uint64_t value)
{
    (void)cpu; (void)reg; (void)value;
    if (!cold_phase) assert(atomic_load(&gic_resets) == 1);
    return HV_SUCCESS;
}
hv_return_t test_get_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, uint64_t *value)
{
    (void)cpu;
    /* Initialization must never read mutable registers as reset defaults. */
    assert(reg == HV_SYS_REG_ID_AA64DFR0_EL1 ||
        reg == HV_SYS_REG_ID_AA64PFR0_EL1);
    *value = 0;
    return HV_SUCCESS;
}
hv_return_t test_set_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, uint64_t value)
{
    assert(cpu >= 100 && cpu < 104);
    if (fail_sysreg && reg == HV_SYS_REG_SCTLR_EL1) return HV_ERROR;
    sysregs[cpu - 100][reg] = value;
    if (!cold_phase) assert(atomic_load(&gic_resets) == 1);
    if (cold_phase && reg == HV_SYS_REG_MPIDR_EL1)
        atomic_fetch_add(&affinities, 1);
    if (!cold_phase && reg == HV_SYS_REG_SCTLR_EL1) {
        assert(value == (SCTLR_RES1 | SCTLR_SED | SCTLR_ITD));
        restored_mmu = true;
        atomic_fetch_add(&restored, 1);
    }
    return HV_SUCCESS;
}
hv_return_t test_set_simd(hv_vcpu_t cpu, hv_simd_fp_reg_t reg,
    hv_simd_fp_uchar16_t value)
{
    (void)cpu; (void)reg; (void)value; return HV_SUCCESS;
}
hv_return_t test_set_vtimer_mask(hv_vcpu_t cpu, bool masked)
{
    (void)cpu; assert(!masked); return HV_SUCCESS;
}
hv_return_t test_vcpus_exit(hv_vcpu_t *cpus, uint32_t count)
{
    (void)cpus; (void)count; return HV_SUCCESS;
}
void arm64_hyperv_reset(struct arm64_hyperv *hv) { (void)hv; }
void arm64_hyperv_set_vp(struct arm64_hyperv *hv, unsigned cpu,
    arm64_hyperv_kick_fn fn, void *arg)
{
    (void)hv; (void)cpu; (void)fn; (void)arg;
}
hv_return_t test_vcpu_create(hv_vcpu_t *cpu, hv_vcpu_exit_t **exit,
    hv_vcpu_config_t config)
{
    (void)config; *exit = NULL;
    if (thread_cpu == 3) usleep(50000); /* Deliberately slow AP creation. */
    *cpu = 100 + thread_cpu;
    atomic_fetch_add(&created, 1);
    return HV_SUCCESS;
}
hv_return_t test_trap_debug(hv_vcpu_t cpu, bool trap)
{ (void)cpu; (void)trap; return HV_SUCCESS; }
hv_return_t test_trap_debug_regs(hv_vcpu_t cpu, bool trap)
{ (void)cpu; (void)trap; return HV_SUCCESS; }
bool get_config_bool_default(const char *path, bool fallback)
{ (void)path; return fallback; }
int arm64_hyperv_enable_timers(struct arm64_hyperv *hv,
    arm64_hyperv_map_fn map, void *arg)
{ (void)hv; (void)map; (void)arg; return 0; }
static void *cold_thread(void *arg)
{
    struct vcpu *cpu = arg;
    thread_cpu = cpu->vcpuid;
    assert(vm_vcpu_init(cpu) == 0);
    assert(atomic_load(&created) == 4 && atomic_load(&affinities) == 4);
    return NULL;
}
static void *reset_thread(void *arg)
{
    struct vcpu *cpu = arg;
    usleep((3 - cpu->vcpuid) * 500);
    atomic_fetch_add(&arrived, 1);
    assert(vcpu_reset(cpu) == (fail_gic ? -1 : 0));
    /* BSP must not boot firmware until every AP restored its cold state. */
    assert(restored_mmu && atomic_load(&restored) == 4);
    assert(!vm_cpu_has_pending_suspend(cpu));
    return NULL;
}
int main(void)
{
    struct vmctx ctx = {0};
    struct vcpu cpus[4] = {0};
    pthread_t threads[4];
    pthread_mutex_init(&ctx.reset_mutex, NULL);
    pthread_cond_init(&ctx.reset_cond, NULL);
    cold_phase = true;
    for (unsigned i = 0; i < 4; i++) {
        cpus[i].ctx = &ctx; cpus[i].vcpuid = i;
        ctx.vcpus[i] = &cpus[i];
    }
    for (unsigned i = 0; i < 4; i++)
        assert(pthread_create(&threads[i], NULL, cold_thread, &cpus[i]) == 0);
    for (unsigned i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    memcpy(cold_sysregs, sysregs, sizeof(sysregs));
    assert(sysregs[0][HV_SYS_REG_SCTLR_EL1] == (SCTLR_RES1 | SCTLR_SED | SCTLR_ITD));
    assert(sysregs[0][HV_SYS_REG_SPSR_EL1] == PSR_DAIF);
    cold_phase = false;
    for (unsigned run = 0; run < 50; run++) {
        arrived = restored = gic_resets = 0;
        fail_gic = run == 49;
        for (unsigned i = 0; i < 4; i++) {
            cpus[i].ctx = &ctx; cpus[i].vcpuid = i; cpus[i].vcpu = i + 100;
            // Apple's GIC reset preserves these CPU interface registers.
            // A leftover priority must not block the next OS clock interrupt.
            active_priorities[i][0] = 1;
            active_priorities[i][1] = 4;
            /* Model active OS controls and dirty firmware-owned context. */
            sysregs[i][HV_SYS_REG_SCTLR_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_SPSR_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_TTBR0_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_TTBR1_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_TCR_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_CNTV_CTL_EL0] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_CNTV_CVAL_EL0] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_VBAR_EL1] = UINT64_MAX;
            sysregs[i][HV_SYS_REG_TPIDR_EL1] = UINT64_MAX;
            ctx.vcpus[i] = &cpus[i];
            atomic_store(&cpus[i].pending_suspend, VM_SUSPEND_RESET);
        }
        for (unsigned i = 0; i < 4; i++)
            assert(pthread_create(&threads[i], NULL, reset_thread, &cpus[i]) == 0);
        for (unsigned i = 0; i < 4; i++) {
            pthread_join(threads[i], NULL);
            assert(cpus[i].vcpu == i + 100); /* preserve GIC topology */
        }
        assert(gic_resets == 1);
        for (unsigned i = 0; i < 4; i++) {
            assert(sysregs[i][HV_SYS_REG_SCTLR_EL1] == cold_sysregs[i][HV_SYS_REG_SCTLR_EL1]);
            assert(sysregs[i][HV_SYS_REG_SPSR_EL1] == cold_sysregs[i][HV_SYS_REG_SPSR_EL1]);
            assert(sysregs[i][HV_SYS_REG_CNTV_CTL_EL0] == 0);
            assert(active_priorities[i][0] == 0);
            assert(active_priorities[i][1] == 0);
            /* Reset must leave firmware-owned context alone. */
            assert(sysregs[i][HV_SYS_REG_TTBR0_EL1] == UINT64_MAX);
            assert(sysregs[i][HV_SYS_REG_TTBR1_EL1] == UINT64_MAX);
            assert(sysregs[i][HV_SYS_REG_TCR_EL1] == UINT64_MAX);
            assert(sysregs[i][HV_SYS_REG_VBAR_EL1] == UINT64_MAX);
            assert(sysregs[i][HV_SYS_REG_TPIDR_EL1] == UINT64_MAX);
            assert(sysregs[i][HV_SYS_REG_CNTV_CVAL_EL0] == UINT64_MAX);
        }
    }
    cold_phase = true;
    fail_sysreg = true;
    assert(vcpu_reset_boot_state(&cpus[0]) == -1);
    puts("HVF reset waits for cold AP creation, preserves warm topology and propagates GIC errors");
    return 0;
}
