// Fakes for the read-only diagnostics written to status.log.
Result splInitialize(void) { return 0; }
void splExit(void) {}
Result splGetConfig(SplConfigItem i, u64 *o) { *o = (i == (SplConfigItem)65000) ? (1ULL << 56 | 12ULL << 48 | 3ULL << 40) : 0; return 0; }
Result svcGetSystemInfo(u64 *o, u64 id, Handle h, u64 pool) { (void)h; *o = (id == SystemInfoType_TotalPhysicalMemorySize ? 300ULL : 100ULL + pool) << 20; return 0; }
Result svcGetInfo(u64 *o, u32 id, Handle h, u64 s) { (void)h; (void)s; if (id != InfoType_ResourceLimit) return KERNELRESULT(NotFound); *o = 77; return 0; }
Result svcGetResourceLimitCurrentValue(s64 *o, Handle h, LimitableResource w) { (void)h; *o = 10 + w; return 0; }
Result svcGetResourceLimitLimitValue(s64 *o, Handle h, LimitableResource w) { (void)h; *o = 900 + w; return 0; }
