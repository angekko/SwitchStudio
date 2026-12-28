// Fakes for the read-only diagnostics written to status.log.
Result splInitialize(void) { return 0; }
void splExit(void) {}
Result splGetConfig(SplConfigItem i, u64 *o) { *o = (i == (SplConfigItem)65000) ? (1ULL << 56 | 12ULL << 48 | 3ULL << 40) : 0; return 0; }
static volatile unsigned g_sim_free_mb = 198;
Result svcSetHeapSize(void **o, u64 n) { *o = aligned_alloc(0x200000, n); return *o ? 0 : KERNELRESULT(OutOfMemory); }
Result svcGetSystemInfo(u64 *o, u64 id, Handle h, u64 pool) { (void)h; *o = (id == SystemInfoType_TotalPhysicalMemorySize ? 300ULL : pool == 2 && g_sim_free_mb != 198 ? 300ULL - g_sim_free_mb : 100ULL + pool) << 20; return 0; }
Result svcGetInfo(u64 *o, u32 id, Handle h, u64 s) {
    (void)s;
    if (id == InfoType_IdleTickCount) { *o = sim_tick() * 3 / 10; return 0; }           // core 3 is 30% idle
    if (id == InfoType_ThreadTickCount && h == 1) { *o = sim_tick() / 50; return 0; }   // the main thread takes 2%
    if (id != InfoType_ResourceLimit) return KERNELRESULT(NotFound);
    *o = 77;
    return 0;
}
Result svcGetResourceLimitCurrentValue(s64 *o, Handle h, LimitableResource w) { (void)h; *o = 10 + w; return 0; } // tiny numbers: only shown in the log
Result svcGetResourceLimitLimitValue(s64 *o, Handle h, LimitableResource w) { (void)h; *o = g_set_fps == 60 && w == LimitableResource_Memory ? 300 << 20 : 900 + w; return 0; }
