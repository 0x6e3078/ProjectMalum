#include "vma2_kpi.hpp"

/* Match XNU's exact lock order (OSKext::sKextLock -> OSMetaClass::sStalledClassesLock) around
 * every custom OSMetaClass registration. XNU's OSKext::loadKextWithIdentifier() takes sKextLock
 * before calling OSRuntimeInitializeCPP() -> OSMetaClass::preModLoad() (sStalledClassesLock),
 * while OSMetaClass::postModLoad() calls OSKext::lookupKextWithIdentifier() (sKextLock) before
 * releasing sStalledClassesLock. Calling preModLoad() directly without holding sKextLock causes
 * an AB-BA deadlock with concurrent boot kext loads (AppleFSCompressionType*, apfs, nfs). */
extern "C" void *kpi_OSMetaClass_preModLoad(const char *kmodName) {
    malum::IORecursiveLock *klk = kpi_OSKext_sKextLock;
    if (klk) kpi_IORecursiveLockLock(klk);
    void *handle = kpi_OSMetaClass_preModLoad_raw(kmodName);
    if (!handle && klk) kpi_IORecursiveLockUnlock(klk);
    return handle;
}

extern "C" int kpi_OSMetaClass_postModLoad(void *loadHandle) {
    const int rc = kpi_OSMetaClass_postModLoad_raw(loadHandle);
    if (loadHandle) {
        malum::IORecursiveLock *klk = kpi_OSKext_sKextLock;
        if (klk) kpi_IORecursiveLockUnlock(klk);
    }
    return rc;
}
