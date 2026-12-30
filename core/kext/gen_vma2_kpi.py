#!/usr/bin/env python3
"""Auto-generate exact macOS 27.2.1 (vma2) IOKit KPI linker definitions and
vtable slot indices directly from vma2_arm64.img (zero hardcoded magic offsets).

Outputs:
  - <out_dir>/vma2_kpi_addrs.ld   : Linker PROVIDE() bindings for all kernel KPIs
  - <out_dir>/vma2_kpi_slots.hpp  : Verified vtable slot indices & sizes
"""

from __future__ import annotations

import argparse
import os
import struct
from pathlib import Path

VIRT_BASE = 0xfffffe0007004000

# Required kernel KPI symbols exported to C++20 pi5_kext via linker PROVIDE().
# Tuple: (linker_symbol_name, mach_o_symbol_name)
REQUIRED_KPIS: list[tuple[str, str]] = [
    ("kpi_IOLog", "_IOLog"),
    ("kpi_IODelay", "_IODelay"),
    ("kpi_IOSleep", "_IOSleep"),
    ("kpi_ml_io_map", "_ml_io_map"),
    ("kpi_IOMallocData", "_IOMallocData"),
    ("kpi_IOFreeData", "_IOFreeData"),
    ("kpi_IOLockAlloc", "_IOLockAlloc"),
    ("kpi_IOLockLock", "_IOLockLock"),
    ("kpi_IOLockUnlock", "_IOLockUnlock"),
    ("kpi_IOLockFree", "_IOLockFree"),
    ("kpi_IOLockSleep", "_IOLockSleep"),
    ("kpi_IOLockSleepDeadline", "_IOLockSleepDeadline"),
    ("kpi_IOLockWakeup", "_IOLockWakeup"),
    ("kpi_IOSimpleLockAlloc", "_IOSimpleLockAlloc"),
    ("kpi_IOSimpleLockFree", "_IOSimpleLockFree"),
    ("kpi_IOSimpleLockLock", "_IOSimpleLockLock"),
    ("kpi_IOSimpleLockUnlock", "_IOSimpleLockUnlock"),
    ("kpi_IORecursiveLockLock", "_IORecursiveLockLock"),
    ("kpi_IORecursiveLockUnlock", "_IORecursiveLockUnlock"),
    ("kpi_ml_set_interrupts_enabled", "_ml_set_interrupts_enabled"),
    ("kpi_assert_wait_deadline", "_assert_wait_deadline"),
    ("kpi_thread_block", "_thread_block"),
    ("kpi_thread_wakeup_prim", "_thread_wakeup_prim"),
    ("kpi_IOService_registerInterrupt", "__ZN9IOService17registerInterruptEiP8OSObjectPFvS1_PvPS_iES2_"),
    ("kpi_IOService_enableInterrupt", "__ZN9IOService15enableInterruptEi"),
    ("kpi_IOService_disableInterrupt", "__ZN9IOService16disableInterruptEi"),
    ("kpi_IOService_unregisterInterrupt", "__ZN9IOService19unregisterInterruptEi"),
    ("kpi_PE_boot_args", "_PE_boot_args"),
    ("kpi_PE_parse_boot_argn", "_PE_parse_boot_argn"),
    ("kpi_clock_get_uptime", "_clock_get_uptime"),
    ("kpi_read_random", "_read_random"),
    ("kpi_absolutetime_to_nanoseconds", "_absolutetime_to_nanoseconds"),
    ("kpi_mach_absolute_time", "_mach_absolute_time"),
    ("kpi_IOCreateThread", "_IOCreateThread"),
    ("kpi_IOExitThread", "_IOExitThread"),
    ("kpi_current_thread", "_current_thread"),
    ("kpi_panic", "_panic"),
    ("kpi_get_system_inshutdown", "_get_system_inshutdown"),
    ("kpi_thread_policy_set", "_thread_policy_set"),
    ("kpi_nanoseconds_to_absolutetime", "_nanoseconds_to_absolutetime"),
    # Per-CPU idle accounting (PROCESSOR_CPU_LOAD_INFO) for CPU DVFS governor
    ("kpi_processor_info", "_processor_info"),
    ("kpi_cpu_to_processor", "_cpu_to_processor"),
    ("kpi_ml_get_cpu_count", "_ml_get_cpu_count"),
    ("kpi_hz", "_hz"),
    ("kpi_max_mem", "_max_mem"),
    ("kpi_IOFindBSDRoot", "_IOFindBSDRoot"),
    ("kpi_OSKextLoadKextWithIdentifier", "_OSKextLoadKextWithIdentifier"),
    # OSMetaClass & OSObject (raw preModLoad/postModLoad wrapped in osmetaclass_lock.cpp with sKextLock)
    ("kpi_OSMetaClass_preModLoad_raw", "__ZN11OSMetaClass10preModLoadEPKc"),
    ("kpi_OSMetaClass_postModLoad_raw", "__ZN11OSMetaClass11postModLoadEPv"),
    ("kpi_OSMetaClass_ctor", "__ZN11OSMetaClassC2EPKcPKS_j"),
    ("kpi_OSMetaClass_instanceConstructed", "__ZNK11OSMetaClass19instanceConstructedEv"),
    ("kpi_OSMetaClass_getClassSize", "__ZNK11OSMetaClass12getClassSizeEv"),
    ("kpi_OSMetaClassBase_metaCast", "__ZNK15OSMetaClassBase8metaCastEPKc"),
    ("kpi_OSCollectionIterator_getNextObject", "__ZN20OSCollectionIterator13getNextObjectEv"),
    ("kpi_OSObject_retain", "__ZNK8OSObject6retainEv"),
    ("kpi_OSObject_release", "__ZNK8OSObject7releaseEv"),
    ("kpi_OSObject_getRetainCount", "__ZNK8OSObject14getRetainCountEv"),
    ("kpi_OSData_withBytes", "__ZN6OSData9withBytesEPKvj"),
    # IORegistryEntry, IOService & IOReporter
    ("kpi_IOService_getResourceService", "__ZN9IOService18getResourceServiceEv"),
    ("kpi_IOService_getPlatform", "__ZN9IOService11getPlatformEv"),
    ("kpi_IOService_getPMRootDomain", "__ZN9IOService15getPMRootDomainEv"),
    ("kpi_IOPMrootDomain_publishFeature", "__ZN14IOPMrootDomain14publishFeatureEPKcjPj"),
    ("kpi_IOService_serviceMatching", "__ZN9IOService15serviceMatchingEPKcP12OSDictionary"),
    ("kpi_IOService_copyMatchingService", "__ZN9IOService19copyMatchingServiceEP12OSDictionary"),
    ("kpi_IOService_getMatchingServices", "__ZN9IOService19getMatchingServicesEP12OSDictionary"),
    ("kpi_IOPlatformExpert_getConsoleInfo", "__ZN16IOPlatformExpert14getConsoleInfoEP8PE_Video"),
    ("kpi_IOPlatformExpert_setConsoleInfo", "__ZN16IOPlatformExpert14setConsoleInfoEP8PE_Videoj"),
    ("kpi_IOBootFramebuffer_alloc", "__ZNK17IOBootFramebuffer9MetaClass5allocEv"),
    ("kpi_IOBootFramebuffer_probe", "__ZN17IOBootFramebuffer5probeEP9IOServicePi"),
    ("kpi_IOService_alloc", "__ZNK9IOService9MetaClass5allocEv"),
    ("kpi_IOService_ctor", "__ZN9IOServiceC2EPK11OSMetaClass"),
    ("kpi_IOService_init", "__ZN9IOService4initEP12OSDictionary"),
    ("kpi_IOService_attach", "__ZN9IOService6attachEPS_"),
    ("kpi_IOService_detach", "__ZN9IOService6detachEPS_"),
    ("kpi_IOService_start", "__ZN9IOService5startEPS_"),
    ("kpi_IOService_registerService", "__ZN9IOService15registerServiceEj"),
    ("kpi_IOService_publishResource", "__ZN9IOService15publishResourceEPKcP8OSObject"),
    ("kpi_IOStateReporter_with", "__ZN15IOStateReporter4withEP9IOServicetiy"),
    ("kpi_IOStateReporter_setChannelState", "__ZN15IOStateReporter15setChannelStateEyy"),
    ("kpi_IOReporter_addChannel", "__ZN10IOReporter10addChannelEyPKc"),
    ("kpi_IOReporter_configureReport", "__ZN10IOReporter15configureReportEP19IOReportChannelListjPvS2_"),
    ("kpi_IOReporter_updateReport", "__ZN10IOReporter12updateReportEP19IOReportChannelListjPvS2_"),
    ("kpi_IOReportLegend_addReporterLegend", "__ZN14IOReportLegend17addReporterLegendEP9IOServiceP10IOReporterPKcS5_"),
    ("kpi_IORTC_ctor", "__ZN5IORTCC2EPK11OSMetaClass"),
    ("kpi_gMetaClass_IORTC", "__ZN5IORTC10gMetaClassE"),
    ("kpi_vtable_IORTC", "__ZTV5IORTC"),
    ("kpi_clock_get_calendar_microtime", "_clock_get_calendar_microtime"),
    # IONVRAMController (nvram_controller.cpp)
    ("kpi_IONVRAMController_ctor", "__ZN17IONVRAMControllerC2EPK11OSMetaClass"),
    ("kpi_IONVRAMController_registerService", "__ZN17IONVRAMController15registerServiceEj"),
    ("kpi_gMetaClass_IONVRAMController", "__ZN17IONVRAMController10gMetaClassE"),
    ("kpi_vtable_IONVRAMController", "__ZTV17IONVRAMController"),
    ("kpi_IOService_terminate", "__ZN9IOService9terminateEj"),
    ("kpi_IORegistryEntry_alloc", "__ZNK15IORegistryEntry9MetaClass5allocEv"),
    ("kpi_IORegistryEntry_init", "__ZN15IORegistryEntry4initEP12OSDictionary"),
    ("kpi_IORegistryEntry_setName", "__ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane"),
    ("kpi_IORegistryEntry_setLocation", "__ZN15IORegistryEntry11setLocationEPKcPK15IORegistryPlane"),
    ("kpi_IORegistryEntry_setPropStr", "__ZN15IORegistryEntry11setPropertyEPKcS1_"),
    ("kpi_IORegistryEntry_setPropU64", "__ZN15IORegistryEntry11setPropertyEPKcyj"),
    ("kpi_IORegistryEntry_setPropBool", "__ZN15IORegistryEntry11setPropertyEPKcb"),
    ("kpi_IORegistryEntry_setPropObj", "__ZN15IORegistryEntry11setPropertyEPKcP8OSObject"),
    ("kpi_IORegistryEntry_getRegistryEntryID", "__ZN15IORegistryEntry18getRegistryEntryIDEv"),
    ("kpi_IORegistryEntry_getRegistryRoot", "__ZN15IORegistryEntry15getRegistryRootEv"),
    ("kpi_IORegistryEntry_getPlane", "__ZN15IORegistryEntry8getPlaneEPKc"),
    ("kpi_IORegistryEntry_makePlane", "__ZN15IORegistryEntry9makePlaneEPKc"),
    ("kpi_IORegistryEntry_attachToParent", "__ZN15IORegistryEntry14attachToParentEPS_PK15IORegistryPlane"),
    ("kpi_IORegistryEntry_detachFromParent", "__ZN15IORegistryEntry16detachFromParentEPS_PK15IORegistryPlane"),
    ("kpi_IORegistryEntry_copyParentEntry", "__ZNK15IORegistryEntry15copyParentEntryEPK15IORegistryPlane"),
    ("kpi_IORegistryEntry_isParent", "__ZNK15IORegistryEntry8isParentEPS_PK15IORegistryPlaneb"),
    ("kpi_IORegistryEntry_copyProperty", "__ZNK15IORegistryEntry12copyPropertyEPKc"),
    ("kpi_IORegistryEntry_fromPath", "__ZN15IORegistryEntry8fromPathEPKcPK15IORegistryPlanePcPiPS_"),
    ("kpi_gMetaClass_IORegistryEntry", "__ZN15IORegistryEntry10gMetaClassE"),
    ("kpi_gIODTPlane", "_gIODTPlane"),
    ("kpi_gIOServicePlane", "_gIOServicePlane"),
    ("kpi_IOBSDNameMatching", "_IOBSDNameMatching"),
    ("kpi_IOBSDRegistryEntryForDeviceTree", "_IOBSDRegistryEntryForDeviceTree"),
    ("kpi_uuid_parse", "_uuid_parse"),
    # IOBlockStorageDevice
    ("kpi_IOBlockStorageDevice_ctor", "__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass"),
    ("kpi_IOBlockStorageDevice_init", "__ZN20IOBlockStorageDevice4initEP12OSDictionary"),
    # IOBlockStorageDriver of the startup disk (apple_block_raw.cpp)
    ("kpi_IOStorage_read", "__ZN9IOStorage4readEP9IOServiceyP18IOMemoryDescriptorP19IOStorageAttributesPy"),
    ("kpi_IOStorage_write", "__ZN9IOStorage5writeEP9IOServiceyP18IOMemoryDescriptorP19IOStorageAttributesPy"),
    ("kpi_IOBlockStorageDriver_synchronize", "__ZN20IOBlockStorageDriver11synchronizeEP9IOServiceyyj"),
    ("kpi_IOService_isInactive", "__ZNK9IOService10isInactiveEv"),
    ("kpi_OSNumber_unsigned64BitValue", "__ZNK8OSNumber18unsigned64BitValueEv"),
    # IOUserClient, IOAccelerator, IOGPU, IOMobileFramebuffer, IOEthernetInterface
    ("kpi_IOUserClient_ctor", "__ZN12IOUserClientC2EPK11OSMetaClass"),
    ("kpi_IOUserClient_initWithTask4", "__ZN12IOUserClient12initWithTaskEP4taskPvjP12OSDictionary"),
    ("kpi_IOUserClient_clientHasPrivilege", "__ZN12IOUserClient18clientHasPrivilegeEPvPKc"),
    ("kpi_IOUserClient_copyClientEntitlement", "__ZN12IOUserClient21copyClientEntitlementEP4taskPKc"),
    ("kpi_IOUserClient_setAsyncReference64", "__ZN12IOUserClient19setAsyncReference64EPyP8ipc_portyyP4task"),
    ("kpi_ipc_port_release_send", "_ipc_port_release_send"),
    ("kpi_copyout", "_copyout"),
    ("kpi_current_task", "_current_task"),
    ("kpi_get_task_map", "_get_task_map"),
    ("kpi_mach_vm_region", "_mach_vm_region"),
    ("kpi_proc_selfpid", "_proc_selfpid"),
    ("kpi_proc_find", "_proc_find"),
    ("kpi_proc_rele", "_proc_rele"),
    ("kpi_csproc_get_platform_binary", "_csproc_get_platform_binary"),
    ("kpi_kauth_getuid", "_kauth_getuid"),
    ("kpi_kauth_cred_get", "_kauth_cred_get"),
    ("kpi_kauth_cred_getuid", "_kauth_cred_getuid"),
    ("kpi_IOAccelerator_ctor", "__ZN13IOAcceleratorC2EPK11OSMetaClass"),
    ("kpi_IOGPU_ctor", "__ZN5IOGPUC2EPK11OSMetaClass"),
    ("kpi_IOMobileFramebuffer_ctor", "__ZN19IOMobileFramebufferC2EPK11OSMetaClass"),
    ("kpi_IOMobileFramebufferLegacy_ctor", "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass"),
    ("kpi_IOEthernetInterface_ctor", "__ZN19IOEthernetInterfaceC2EPK11OSMetaClass"),
    # IOSurface
    ("kpi_IOSurfaceRoot_lookupSurface", "__ZN13IOSurfaceRoot13lookupSurfaceEjP4task"),
    ("kpi_IOSurface_getMemoryDescriptor", "__ZNK9IOSurface19getMemoryDescriptorEv"),
    ("kpi_IOSurface_getWidth", "__ZNK9IOSurface8getWidthEv"),
    ("kpi_IOSurface_getHeight", "__ZNK9IOSurface9getHeightEv"),
    ("kpi_IOSurface_getBytesPerRow", "__ZNK9IOSurface14getBytesPerRowEv"),
    ("kpi_IOSurface_getBytesPerElement", "__ZNK9IOSurface18getBytesPerElementEv"),
    ("kpi_IOSurface_getPixelFormat", "__ZNK9IOSurface14getPixelFormatEv"),
    ("kpi_IOSurface_copyValue", "__ZNK9IOSurface9copyValueEPKcPj"),
    ("kpi_IOSurface_getBulkAttachments", "__ZNK9IOSurface18getBulkAttachmentsEP34IOSurfaceColorAndSpatialKeysStructPm"),
    ("kpi_OSMetaClass_getClassName", "__ZNK11OSMetaClass12getClassNameEv"),
    ("kpi_OSString_getCStringNoCopy", "__ZNK8OSString16getCStringNoCopyEv"),
    ("kpi_OSData_getBytesNoCopy", "__ZNK6OSData14getBytesNoCopyEv"),
    ("kpi_OSData_getLength", "__ZNK6OSData9getLengthEv"),
    # IOMemoryDescriptor / IOBufferMemoryDescriptor / IOMemoryMap
    ("kpi_IOMemoryDescriptor_withPhysicalAddress", "__ZN18IOMemoryDescriptor19withPhysicalAddressEyyj"),
    ("kpi_IOMemoryDescriptor_map", "__ZN18IOMemoryDescriptor3mapEj"),
    ("kpi_IOMemoryMap_getVirtualAddress", "__ZN11IOMemoryMap17getVirtualAddressEv"),
    ("kpi_IOBufferMemoryDescriptor_withOptions", "__ZN24IOBufferMemoryDescriptor11withOptionsEjmm"),
    ("kpi_IOBufferMemoryDescriptor_getBytesNoCopy", "__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv"),
    ("kpi_IOMemoryDescriptor_getDirection", "__ZNK18IOMemoryDescriptor12getDirectionEv"),
    ("kpi_IOMemoryDescriptor_getLength", "__ZNK18IOMemoryDescriptor9getLengthEv"),
    ("kpi_IOMemoryDescriptor_readBytes", "__ZN18IOMemoryDescriptor9readBytesEyPvy"),
    ("kpi_IOMemoryDescriptor_writeBytes", "__ZN18IOMemoryDescriptor10writeBytesEyPKvy"),
    ("kpi_IOGeneralMemoryDescriptor_prepare", "__ZN25IOGeneralMemoryDescriptor7prepareEj"),
    ("kpi_IOGeneralMemoryDescriptor_complete", "__ZN25IOGeneralMemoryDescriptor8completeEj"),
    ("kpi_IOGeneralMemoryDescriptor_getPhysicalSegment", "__ZN25IOGeneralMemoryDescriptor18getPhysicalSegmentEyPyj"),
    # BSD Networking KPI (ifnet, ether, mbuf, bpf) for native Gigabit en0
    ("kpi_ifnet_allocate", "_ifnet_allocate"),
    ("kpi_ifnet_attach", "_ifnet_attach"),
    ("kpi_ifnet_release", "_ifnet_release"),
    ("kpi_ifnet_event", "_ifnet_event"),
    ("kpi_ifnet_input_extended", "_ifnet_input_extended"),
    ("kpi_ifnet_softc", "_ifnet_softc"),
    ("kpi_ifnet_flags", "_ifnet_flags"),
    ("kpi_ifnet_set_flags", "_ifnet_set_flags"),
    ("kpi_ifnet_set_eflags", "_ifnet_set_eflags"),
    ("kpi_ifnet_set_offload", "_ifnet_set_offload"),
    ("kpi_ifnet_set_mtu", "_ifnet_set_mtu"),
    ("kpi_ifnet_set_tso_mtu", "_ifnet_set_tso_mtu"),
    ("kpi_ifnet_set_addrlen", "_ifnet_set_addrlen"),
    ("kpi_ifnet_set_hdrlen", "_ifnet_set_hdrlen"),
    ("kpi_ifnet_set_baudrate", "_ifnet_set_baudrate"),
    ("kpi_ifnet_set_lladdr", "_ifnet_set_lladdr"),
    ("kpi_ifnet_stat_increment", "_ifnet_stat_increment"),
    ("kpi_ifnet_stat_increment_out", "_ifnet_stat_increment_out"),
    ("kpi_ifnet_link_status_report", "_ifnet_link_status_report"),
    ("kpi_ether_demux", "_ether_demux"),
    ("kpi_ether_frameout", "_ether_frameout"),
    ("kpi_ether_add_proto", "_ether_add_proto"),
    ("kpi_ether_del_proto", "_ether_del_proto"),
    ("kpi_ether_check_multi", "_ether_check_multi"),
    ("kpi_ether_ioctl", "_ether_ioctl"),
    ("kpi_mbuf_allocpacket", "_mbuf_allocpacket"),
    ("kpi_mbuf_freem", "_mbuf_freem"),
    ("kpi_mbuf_data", "_mbuf_data"),
    ("kpi_mbuf_len", "_mbuf_len"),
    ("kpi_mbuf_setlen", "_mbuf_setlen"),
    ("kpi_mbuf_setdata", "_mbuf_setdata"),
    ("kpi_mbuf_data_to_physical", "_mbuf_data_to_physical"),
    ("kpi_mbuf_next", "_mbuf_next"),
    ("kpi_mbuf_setnextpkt", "_mbuf_setnextpkt"),
    ("kpi_mbuf_pkthdr_len", "_mbuf_pkthdr_len"),
    ("kpi_mbuf_pkthdr_setlen", "_mbuf_pkthdr_setlen"),
    ("kpi_mbuf_pkthdr_setrcvif", "_mbuf_pkthdr_setrcvif"),
    ("kpi_mbuf_pkthdr_setheader", "_mbuf_pkthdr_setheader"),
    ("kpi_mbuf_set_csum_performed", "_mbuf_set_csum_performed"),
    ("kpi_mbuf_copydata", "_mbuf_copydata"),
    ("kpi_mbuf_get_tso_requested", "_mbuf_get_tso_requested"),
    ("kpi_bpfattach", "_bpfattach"),
    ("kpi_bpf_tap_in", "_bpf_tap_in"),
    ("kpi_bpf_tap_out", "_bpf_tap_out"),
    # IOHIDDevice & OSString/OSNumber KPIs (RP1 USB 3.0 xHCI HID keyboard/mouse)
    ("kpi_OSString_withCString", "__ZN8OSString11withCStringEPKc"),
    ("kpi_OSNumber_withNumber", "__ZN8OSNumber10withNumberEyj"),
    ("kpi_IOHIDDevice_ctor", "__ZN11IOHIDDeviceC2EPK11OSMetaClass"),
    ("kpi_IOHIDDevice_init", "__ZN11IOHIDDevice4initEP12OSDictionary"),
    ("kpi_IOHIDDevice_start", "__ZN11IOHIDDevice5startEP9IOService"),
    ("kpi_IOHIDDevice_handleReport", "__ZN11IOHIDDevice12handleReportEP18IOMemoryDescriptor15IOHIDReportTypej"),
    # AppleSMC & IOHIDEventService thermal / button sensors
    ("kpi_gMetaClass_AppleSMC", "__ZN8AppleSMC10gMetaClassE"),
    ("kpi_vtable_AppleSMC", "__ZTV8AppleSMC"),
    ("kpi_vtable_IOHIDEventService", "__ZTV17IOHIDEventService"),
    ("kpi_gMetaClass_IOHIDEventService", "__ZN17IOHIDEventService10gMetaClassE"),
    ("kpi_IOHIDEventService_ctor", "__ZN17IOHIDEventServiceC2EPK11OSMetaClass"),
    ("kpi_IOHIDEventService_init", "__ZN17IOHIDEventService4initEP12OSDictionary"),
    ("kpi_IOHIDEventService_start", "__ZN17IOHIDEventService5startEP9IOService"),
    ("kpi_IOHIDEventService_handleStart", "__ZN17IOHIDEventService11handleStartEP9IOService"),
    ("kpi_IOHIDEventService_dispatchEvent", "__ZN17IOHIDEventService13dispatchEventEP10IOHIDEventj"),
    ("kpi_IOHIDEvent_keyboardEvent", "__ZN10IOHIDEvent13keyboardEventEyjjbj"),
    ("kpi_IOHIDEvent_temperatureEvent", "__ZN10IOHIDEvent16temperatureEventEyij"),
    ("kpi_IOHIDEvent_getIntegerValue", "__ZN10IOHIDEvent15getIntegerValueEjj"),
    ("kpi_IOWorkLoop_workLoop", "__ZN10IOWorkLoop8workLoopEv"),
    # IOMobileFramebufferLegacy & IOAVFamily display driver
    ("kpi_IOMobileFramebufferLegacy_init", "__ZN25IOMobileFramebufferLegacy4initEP12OSDictionary"),
    ("kpi_IOMFBLegacy_update_swap_info_state_gated",
     "__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState"),
    ("kpi_IOMFBLegacy_swap_info_notify_dispatch_gated",
     "__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE"),
    ("kpi_IOUserClient_sendAsyncResult64WithOptions", "__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj"),
    ("kpi_IOAVVideoTimingElement_withData",
     "__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard"),
    ("kpi_IOAVVideoTimingElement_setIsPreferred", "__ZN22IOAVVideoTimingElement14setIsPreferredEb"),
    ("kpi_IOAVVideoTimingElement_setColorElements", "__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray"),
    ("kpi_IOAVVideoColorElement_withCapabilities",
     "__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding"
     "26IOAVVideoColorDynamicRange18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet"),
    ("kpi_gMetaClass_IOAVVideoTimingElement", "__ZN22IOAVVideoTimingElement10gMetaClassE"),
    ("kpi_gMetaClass_IOAVVideoColorElement", "__ZN21IOAVVideoColorElement10gMetaClassE"),
    ("kpi_OSArray_withCapacity", "__ZN7OSArray12withCapacityEj"),
    ("kpi_OSArray_setObject", "__ZN7OSArray9setObjectEPK15OSMetaClassBase"),
    ("kpi_OSDictionary_withCapacity", "__ZN12OSDictionary12withCapacityEj"),
    ("kpi_OSDictionary_setObject", "__ZN12OSDictionary9setObjectEPKcPK15OSMetaClassBase"),
    ("kpi_OSDictionary_getObject", "__ZNK12OSDictionary9getObjectEPKc"),
    ("kpi_OSBoolean_withBoolean", "__ZN9OSBoolean11withBooleanEb"),
    ("kpi_kOSBooleanTrue", "_kOSBooleanTrue"),
    ("kpi_kOSBooleanFalse", "_kOSBooleanFalse"),
    ("kpi_IOSurface_getLockSeed", "__ZNK9IOSurface11getLockSeedEv"),
    ("kpi_IOSurface_getImageOriginAndExtents", "__ZN9IOSurface24getImageOriginAndExtentsEv"),
    ("kpi_IOMFBLegacy_note_vbl_ISR", "__ZN25IOMobileFramebufferLegacy12note_vbl_ISREj"),
    ("kpi_memcpy", "_memcpy"),
    ("kpi_bzero", "_bzero"),
    # Apple USB stack on RP1 (apple_usb.cpp): wrapped imports, hook return targets, cache control
    ("kpi_IODMACommand_OutputHost64", "__ZN12IODMACommand12OutputHost64EPS_NS_9Segment64EPvj"),
    ("kpi_IODMACommand_prepare", "__ZN12IODMACommand7prepareEyybb"),
    ("kpi_IODMACommand_complete", "__ZN12IODMACommand8completeEbb"),
    ("kpi_IOMemoryDescriptor_getPhysicalAddress", "__ZN18IOMemoryDescriptor18getPhysicalAddressEv"),
    ("kpi_AppleUSBHostDMABufferMemoryDescriptor_inTaskWithOptions",
     "__ZN37AppleUSBHostDMABufferMemoryDescriptor17inTaskWithOptionsEP4taskjmmjP8IOMapper"),
    ("kpi_AppleUSBXHCIPCI_start", "__ZN15AppleUSBXHCIPCI5startEP9IOService"),
    ("kpi_AppleUSBXHCI_interruptOccurred", "__ZN12AppleUSBXHCI17interruptOccurredEP22IOInterruptEventSourcei"),
    ("kpi_AppleUSBHostDMABufferMemoryDescriptor_getPhysicalSegment",
     "__ZN37AppleUSBHostDMABufferMemoryDescriptor18getPhysicalSegmentEyPyj"),
    ("kpi_AppleVirtualPlatformPCIEInterruptResolver_setDeviceInterrupts",
     "__ZN41AppleVirtualPlatformPCIEInterruptResolver19setDeviceInterruptsEP9IOServicePjj"),
    ("kpi_IOSetProcessorCacheMode", "_IOSetProcessorCacheMode"),
    ("kpi_ml_static_ptovirt", "_ml_static_ptovirt"),
    ("kpi_IOMemoryDescriptor_performOperation", "__ZN18IOMemoryDescriptor16performOperationEjyy"),
    ("kpi_kernel_task", "_kernel_task"),
    # Serial (IORS232SerialStreamSync) & sysctl/proc helpers (40-pin UART0 & Bluetooth CYW43455)
    ("kpi_sysctl_handle_int", "_sysctl_handle_int"),
    ("kpi_proc_selfname", "_proc_selfname"),
    ("kpi_PE_get_default", "_PE_get_default"),
    ("kpi_IORS232SerialStreamSync_ctor", "__ZN23IORS232SerialStreamSyncC2EPK11OSMetaClass"),
    ("kpi_vtable_IORS232SerialStreamSync", "__ZTV23IORS232SerialStreamSync"),
    ("kpi_gMetaClass_IORS232SerialStreamSync", "__ZN23IORS232SerialStreamSync10gMetaClassE"),
    # IOAudioFamily (native HDMI audio)
    ("kpi_vtable_IOAudioDevice", "__ZTV13IOAudioDevice"),
    ("kpi_vtable_IOAudioEngine", "__ZTV13IOAudioEngine"),
    ("kpi_gMetaClass_IOAudioDevice", "__ZN13IOAudioDevice10gMetaClassE"),
    ("kpi_gMetaClass_IOAudioEngine", "__ZN13IOAudioEngine10gMetaClassE"),
    ("kpi_gMetaClass_IOAudioStream", "__ZN13IOAudioStream10gMetaClassE"),
    ("kpi_IOAudioDevice_ctor", "__ZN13IOAudioDeviceC2EPK11OSMetaClass"),
    ("kpi_IOAudioDevice_dtor", "__ZN13IOAudioDeviceD1Ev"),
    ("kpi_IOAudioDevice_start", "__ZN13IOAudioDevice5startEP9IOService"),
    ("kpi_IOAudioDevice_init", "__ZN13IOAudioDevice4initEP12OSDictionary"),
    ("kpi_IOAudioDevice_initHardware", "__ZN13IOAudioDevice12initHardwareEP9IOService"),
    ("kpi_IOAudioDevice_getPowerState", "__ZN13IOAudioDevice13getPowerStateEv"),
    ("kpi_IOAudioDevice_getPendingPowerState", "__ZN13IOAudioDevice20getPendingPowerStateEv"),
    ("kpi_IOAudioDevice_setDeviceName", "__ZN13IOAudioDevice13setDeviceNameEPKc"),
    ("kpi_IOAudioDevice_setManufacturerName", "__ZN13IOAudioDevice19setManufacturerNameEPKc"),
    ("kpi_IOAudioDevice_setDeviceModelName", "__ZN13IOAudioDevice18setDeviceModelNameEPKc"),
    ("kpi_IOAudioDevice_setDeviceTransportType", "__ZN13IOAudioDevice22setDeviceTransportTypeEj"),
    ("kpi_IOAudioDevice_activateAudioEngine", "__ZN13IOAudioDevice19activateAudioEngineEP13IOAudioEngine"),
    ("kpi_IOTimerEventSource_create", "__ZN18IOTimerEventSource16timerEventSourceEjP8OSObjectPFvS1_PS_E"),
    ("kpi_IOTimerEventSource_setTimeoutMS", "__ZN18IOTimerEventSource12setTimeoutMSEj"),
    ("kpi_IOTimerEventSource_cancelTimeout", "__ZN18IOTimerEventSource13cancelTimeoutEv"),
    ("kpi_IOWorkLoop_addEventSource", "__ZN10IOWorkLoop14addEventSourceEP13IOEventSource"),
    ("kpi_IOWorkLoop_removeEventSource", "__ZN10IOWorkLoop17removeEventSourceEP13IOEventSource"),
    ("kpi_IOAudioEngine_ctor", "__ZN13IOAudioEngineC2EPK11OSMetaClass"),
    ("kpi_IOAudioEngine_dtor", "__ZN13IOAudioEngineD1Ev"),
    ("kpi_IOAudioEngine_free", "__ZN13IOAudioEngine4freeEv"),
    ("kpi_IOAudioEngine_init", "__ZN13IOAudioEngine4initEP12OSDictionary"),
    ("kpi_IOAudioEngine_initHardware", "__ZN13IOAudioEngine12initHardwareEP9IOService"),
    ("kpi_IOAudioEngine_getState", "__ZN13IOAudioEngine8getStateEv"),
    ("kpi_IOAudioEngine_getWorkLoop", "__ZNK13IOAudioEngine11getWorkLoopEv"),
    ("kpi_IOAudioEngine_stop", "__ZN13IOAudioEngine4stopEP9IOService"),
    ("kpi_IOAudioEngine_startAudioEngine", "__ZN13IOAudioEngine16startAudioEngineEv"),
    ("kpi_IOAudioEngine_stopAudioEngine", "__ZN13IOAudioEngine15stopAudioEngineEv"),
    ("kpi_IOAudioEngine_incrementActiveUserClients", "__ZN13IOAudioEngine26incrementActiveUserClientsEv"),
    ("kpi_IOAudioEngine_decrementActiveUserClients", "__ZN13IOAudioEngine26decrementActiveUserClientsEv"),
    ("kpi_IOAudioEngine_startClient", "__ZN13IOAudioEngine11startClientEP23IOAudioEngineUserClient"),
    ("kpi_IOAudioEngine_setSampleRate", "__ZN13IOAudioEngine13setSampleRateEPK18_IOAudioSampleRate"),
    ("kpi_IOAudioEngine_addAudioStream", "__ZN13IOAudioEngine14addAudioStreamEP13IOAudioStream"),
    ("kpi_IOAudioEngine_hardwareSampleRateChanged",
     "__ZN13IOAudioEngine25hardwareSampleRateChangedEPK18_IOAudioSampleRate"),
    ("kpi_IOAudioEngine_pauseAudioEngine", "__ZN13IOAudioEngine16pauseAudioEngineEv"),
    ("kpi_IOAudioEngine_resumeAudioEngine", "__ZN13IOAudioEngine17resumeAudioEngineEv"),
    ("kpi_IOAudioEngine_beginConfigurationChange", "__ZN13IOAudioEngine24beginConfigurationChangeEv"),
    ("kpi_IOAudioEngine_completeConfigurationChange", "__ZN13IOAudioEngine27completeConfigurationChangeEv"),
    ("kpi_IOAudioEngine_setDescription", "__ZN13IOAudioEngine14setDescriptionEPKc"),
    ("kpi_IOAudioEngine_setSampleOffset", "__ZN13IOAudioEngine15setSampleOffsetEj"),
    ("kpi_IOAudioEngine_setNumSampleFramesPerBuffer", "__ZN13IOAudioEngine27setNumSampleFramesPerBufferEj"),
    ("kpi_IOAudioEngine_takeTimeStamp", "__ZN13IOAudioEngine13takeTimeStampEbPy"),
    ("kpi_IOAudioEngine_eraseOutputSamples",
     "__ZN13IOAudioEngine18eraseOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream"),
    ("kpi_IOAudioStream_alloc", "__ZNK13IOAudioStream9MetaClass5allocEv"),
    ("kpi_IOAudioStream_initWithAudioEngine",
     "__ZN13IOAudioStream19initWithAudioEngineEP13IOAudioEngine23_IOAudioStreamDirectionjPKcP12OSDictionary"),
    ("kpi_IOAudioStream_setSampleBuffer", "__ZN13IOAudioStream15setSampleBufferEPvj"),
    ("kpi_IOAudioStream_addAvailableFormat",
     "__ZN13IOAudioStream18addAvailableFormatEPK20_IOAudioStreamFormatPK18_IOAudioSampleRateS5_PKPFiPKvPvjjS2_PS_Ej"),
    ("kpi_IOAudioStream_clearAvailableFormats", "__ZN13IOAudioStream21clearAvailableFormatsEv"),
    ("kpi_IOAudioStream_hardwareFormatChanged",
     "__ZN13IOAudioStream21hardwareFormatChangedEPK20_IOAudioStreamFormat"),
    ("kpi_IOAudioStream_setFormat", "__ZN13IOAudioStream9setFormatEPK20_IOAudioStreamFormatb"),
    # IOAudioFamily controls (HDMI audio software volume / mute)
    ("kpi_IOAudioLevelControl_createVolumeControl", "__ZN19IOAudioLevelControl19createVolumeControlEiiiiijPKcjj"),
    ("kpi_IOAudioToggleControl_createMuteControl", "__ZN20IOAudioToggleControl17createMuteControlEbjPKcjj"),
    ("kpi_IOAudioControl_setValueChangeHandler", "__ZN14IOAudioControl21setValueChangeHandlerEPFiP8OSObjectPS_iiES1_"),
    ("kpi_IOAudioControl_getIntValue", "__ZN14IOAudioControl11getIntValueEv"),
    ("kpi_IOAudioEngine_addDefaultAudioControl", "__ZN13IOAudioEngine22addDefaultAudioControlEP14IOAudioControl"),
    # IO80211 / IOSkywalk / CoreCapture (native macOS Wi-Fi menu)
    ("kpi_IO80211Controller_ctor", "__ZN17IO80211ControllerC2EPK11OSMetaClass"),
    ("kpi_IO80211Controller_alloc", "__ZN17IO80211ControllernwEm"),
    ("kpi_IO80211Controller_init", "__ZN17IO80211Controller4initEP12OSDictionary"),
    ("kpi_IO80211Controller_start", "__ZN17IO80211Controller5startEP9IOService"),
    ("kpi_IO80211Controller_stop", "__ZN17IO80211Controller4stopEP9IOService"),
    ("kpi_IONetworkController_publishMediumDictionary",
     "__ZN19IONetworkController23publishMediumDictionaryEPK12OSDictionary"),
    ("kpi_IONetworkController_setSelectedMedium",
     "__ZN19IONetworkController17setSelectedMediumEPK15IONetworkMedium"),
    ("kpi_IONetworkMedium_medium", "__ZN15IONetworkMedium6mediumEjyjjPKc"),
    ("kpi_IONetworkMedium_addMedium", "__ZN15IONetworkMedium9addMediumEP12OSDictionaryPKS_"),
    ("kpi_IO80211Controller_postMessage",
     "__ZN17IO80211Controller11postMessageEP23IO80211SkywalkInterfacejPvmb"),
    ("kpi_IO80211Controller_postMessageSync",
     "__ZN17IO80211Controller15postMessageSyncEP23IO80211SkywalkInterfacejPvmb"),
    ("kpi_IO80211Controller_getControllerMonitor", "__ZN17IO80211Controller20getControllerMonitorEv"),
    ("kpi_IO80211ControllerMonitor_getDriverAvailable",
     "__ZN24IO80211ControllerMonitor18getDriverAvailableEv"),
    ("kpi_IO80211Controller_getCommandGate", "__ZNK17IO80211Controller21getIO80211CommandGateEv"),
    ("kpi_IO80211CommandGate_runAction",
     "__ZN18IO80211CommandGate9runActionEPFiP8OSObjectPvS2_S2_S2_ES2_S2_S2_S2_"),
    ("kpi_IO80211Controller_attachInterface",
     "__ZN17IO80211Controller15attachInterfaceEP8OSObjectP9IOService"),
    ("kpi_IO80211Controller_detachInterface", "__ZN17IO80211Controller15detachInterfaceEP8OSObjectb"),
    ("kpi_gMetaClass_IO80211Controller", "__ZN17IO80211Controller10gMetaClassE"),
    ("kpi_vtable_IO80211Controller", "__ZTV17IO80211Controller"),
    ("kpi_IO80211InfraProtocol_ctor", "__ZN20IO80211InfraProtocolC2EPK11OSMetaClass"),
    ("kpi_IO80211InfraProtocol_alloc", "__ZN20IO80211InfraProtocolnwEm"),
    ("kpi_IO80211InfraInterface_init", "__ZN21IO80211InfraInterface4initEv"),
    ("kpi_IO80211SkywalkInterface_init", "__ZN23IO80211SkywalkInterface4initEP9IOServiceP10ether_addr"),
    ("kpi_IO80211InfraInterface_start", "__ZN21IO80211InfraInterface5startEP9IOService"),
    ("kpi_IO80211InfraInterface_stop", "__ZN21IO80211InfraInterface4stopEP9IOService"),
    ("kpi_IO80211SkywalkInterface_setInterfaceRole", "__ZN23IO80211SkywalkInterface16setInterfaceRoleEj"),
    ("kpi_IO80211InfraInterface_registerInfraEthernetInterface",
     "__ZN21IO80211InfraInterface30registerInfraEthernetInterface"
     "EPN26IOSkywalkEthernetInterface16RegistrationInfoEPP20IOSkywalkPacketQueuej"
     "P25IOSkywalkPacketBufferPoolS7_"),
    ("kpi_gMetaClass_IO80211InfraProtocol", "__ZN20IO80211InfraProtocol10gMetaClassE"),
    ("kpi_vtable_IO80211InfraProtocol", "__ZTV20IO80211InfraProtocol"),
    ("kpi_IO80211WorkQueue_workQueue", "__ZN16IO80211WorkQueue9workQueueEv"),
    ("kpi_CCPipe_withOwnerNameCapacity",
     "__ZN6CCPipe21withOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions"),
    ("kpi_CCLogPipe_start", "__ZN9CCLogPipe5startEP9IOService"),
    ("kpi_CCDataPipe_start", "__ZN10CCDataPipe5startEP9IOService"),
    ("kpi_CCLogStream_withPipeAndName",
     "__ZN11CCLogStream15withPipeAndNameEP6CCPipePKcPK15CCStreamOptions"),
    ("kpi_CCDataStream_withPipeAndName",
     "__ZN12CCDataStream15withPipeAndNameEP6CCPipePKcPK15CCStreamOptions"),
    ("kpi_CCFaultReporter_withStreamWorkloop",
     "__ZN15CCFaultReporter18withStreamWorkloopEP12CCDataStreamP10IOWorkLoop"),
    ("kpi_IO80211FaultReporter_allocWithParams",
     "__ZN20IO80211FaultReporter15allocWithParamsEP15CCFaultReporter"),
    ("kpi_IOSkywalkEthernetInterface_initRegistrationInfo",
     "__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm"),
    ("kpi_IOSkywalkNetworkInterface_deferBSDAttach",
     "__ZN25IOSkywalkNetworkInterface14deferBSDAttachEb"),
    ("kpi_IOSkywalkPacketBufferPool_withName",
     "__ZN25IOSkywalkPacketBufferPool8withNameEPKcP8OSObjectjPKNS_11PoolOptionsE"),
    ("kpi_IOSkywalkRxCompletionQueue_withPool",
     "__ZN26IOSkywalkRxCompletionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObject"
     "PFjS3_PS_PP15IOSkywalkPacketjPvES8_j"),
    ("kpi_IOSkywalkTxCompletionQueue_withPool",
     "__ZN26IOSkywalkTxCompletionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObject"
     "PFjS3_PS_PP15IOSkywalkPacketjPvES8_j"),
    ("kpi_IOSkywalkTxSubmissionQueue_withPool",
     "__ZN26IOSkywalkTxSubmissionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObject"
     "PFjS3_PS_PKP15IOSkywalkPacketjPvES9_j"),
    ("kpi_SkywalkPool_allocatePacket",
     "__ZN25IOSkywalkPacketBufferPool14allocatePacketEPP15IOSkywalkPacketj"),
    ("kpi_SkywalkPool_deallocatePacket",
     "__ZN25IOSkywalkPacketBufferPool16deallocatePacketEP15IOSkywalkPacket"),
    ("kpi_SkywalkPacket_prepare",
     "__ZN15IOSkywalkPacket7prepareEP20IOSkywalkPacketQueueyj"),
    ("kpi_SkywalkPacket_getPacketBuffers",
     "__ZNK15IOSkywalkPacket16getPacketBuffersEPP21IOSkywalkPacketBufferj"),
    ("kpi_SkywalkPacket_getPacketBufferCount",
     "__ZNK15IOSkywalkPacket20getPacketBufferCountEv"),
    ("kpi_SkywalkPacket_setDataOffsetAndLength",
     "__ZN15IOSkywalkPacket22setDataOffsetAndLengthEtj"),
    ("kpi_SkywalkNetworkPacket_setLinkHeaderLength",
     "__ZN22IOSkywalkNetworkPacket19setLinkHeaderLengthEh"),
    ("kpi_SkywalkBuffer_getBufferSize", "__ZNK21IOSkywalkPacketBuffer13getBufferSizeEv"),
    ("kpi_SkywalkBuffer_getDataLength", "__ZNK21IOSkywalkPacketBuffer13getDataLengthEv"),
    ("kpi_SkywalkBuffer_getDataOffset", "__ZNK21IOSkywalkPacketBuffer13getDataOffsetEv"),
    ("kpi_SkywalkBuffer_getMemorySegment", "__ZNK21IOSkywalkPacketBuffer16getMemorySegmentEv"),
    ("kpi_SkywalkBuffer_getMemorySegmentOffset",
     "__ZNK21IOSkywalkPacketBuffer22getMemorySegmentOffsetEv"),
    ("kpi_SkywalkMemorySegment_getVirtualAddress",
     "__ZNK22IOSkywalkMemorySegment17getVirtualAddressEv"),
    ("kpi_SkywalkRxQueue_enqueuePackets",
     "__ZN26IOSkywalkRxCompletionQueue14enqueuePacketsEPKP15IOSkywalkPacketjj"),
    ("kpi_SkywalkTxQueue_enqueuePackets",
     "__ZN26IOSkywalkTxCompletionQueue14enqueuePacketsEPKP15IOSkywalkPacketjj"),
    ("kpi_SkywalkTxQueue_completePackets",
     "__ZN26IOSkywalkTxCompletionQueue15completePacketsEPP15IOSkywalkPacketj"),
    # Kernel base vtables & gMetaClass singletons
    ("kpi_vtable_OSMetaClass", "__ZTV11OSMetaClass"),
    ("kpi_vtable_IOService", "__ZTV9IOService"),
    ("kpi_vtable_IOBlockStorageDevice", "__ZTV20IOBlockStorageDevice"),
    ("kpi_vtable_IOUserClient", "__ZTV12IOUserClient"),
    ("kpi_vtable_IOAccelerator", "__ZTV13IOAccelerator"),
    ("kpi_vtable_IOGPU", "__ZTV5IOGPU"),
    ("kpi_vtable_IOMobileFramebuffer", "__ZTV19IOMobileFramebuffer"),
    ("kpi_vtable_IOMobileFramebufferLegacy", "__ZTV25IOMobileFramebufferLegacy"),
    ("kpi_vtable_IOEthernetInterface", "__ZTV19IOEthernetInterface"),
    ("kpi_vtable_IOHIDDevice", "__ZTV11IOHIDDevice"),
    ("kpi_gMetaClass_IOService", "__ZN9IOService10gMetaClassE"),
    ("kpi_gMetaClass_IOBlockStorageDevice", "__ZN20IOBlockStorageDevice10gMetaClassE"),
    ("kpi_gMetaClass_IOUserClient", "__ZN12IOUserClient10gMetaClassE"),
    ("kpi_gMetaClass_IOAccelerator", "__ZN13IOAccelerator10gMetaClassE"),
    ("kpi_gMetaClass_IOGPU", "__ZN5IOGPU10gMetaClassE"),
    ("kpi_gMetaClass_IOBootFramebuffer", "__ZN17IOBootFramebuffer10gMetaClassE"),
    ("kpi_gMetaClass_IOMobileFramebuffer", "__ZN19IOMobileFramebuffer10gMetaClassE"),
    ("kpi_gMetaClass_IOMobileFramebufferLegacy", "__ZN25IOMobileFramebufferLegacy10gMetaClassE"),
    ("kpi_gMetaClass_IOEthernetInterface", "__ZN19IOEthernetInterface10gMetaClassE"),
    ("kpi_gMetaClass_IOHIDDevice", "__ZN11IOHIDDevice10gMetaClassE"),
    ("kpi_gMetaClass_AppleARMIODevice", "__ZN16AppleARMIODevice10gMetaClassE"),
    ("kpi_gMetaClass_AppleUSBHostController", "__ZN22AppleUSBHostController10gMetaClassE"),
    ("kpi_gMetaClass_IOUSBHostDevice", "__ZN15IOUSBHostDevice10gMetaClassE"),
    ("kpi_gMetaClass_AppleSDXC", "__ZN9AppleSDXC10gMetaClassE"),
    ("kpi_gMetaClass_AppleSDXCSlot", "__ZN13AppleSDXCSlot10gMetaClassE"),
    ("kpi_gMetaClass_IOPCIDevice", "__ZN11IOPCIDevice10gMetaClassE"),
]


LC_SYMTAB = 0x2
LC_FILESET_ENTRY = 0x80000035
N_STAB = 0xE0
N_TYPE = 0x0E


def _commands(raw: bytes, header: int):
    """(command, offset) of each load command of the 64-bit Mach-O at `header`."""
    if struct.unpack_from("<I", raw, header)[0] != 0xFEEDFACF:
        raise RuntimeError(f"no 64-bit Mach-O header at {header:#x}")
    offset = header + 32
    for _ in range(struct.unpack_from("<I", raw, header + 16)[0]):
        cmd, size = struct.unpack_from("<2I", raw, offset)
        yield cmd, offset
        offset += size


def load_symbols(kc_path: Path) -> tuple[dict[str, int], dict[int, list[str]]]:
    """The defined symbols of a kernelcache: name to address, and address to names.

    Read here and not with nm: a fileset keeps its symbol tables in its entries, which the nm of some Xcode
    releases does not look into."""
    raw = kc_path.read_bytes()
    headers = [struct.unpack_from("<Q", raw, at + 16)[0] for cmd, at in _commands(raw, 0) if cmd == LC_FILESET_ENTRY]
    syms: dict[str, int] = {}
    addr2sym: dict[int, list[str]] = {}
    for header in headers or [0]:
        found = []
        for cmd, at in _commands(raw, header):
            if cmd != LC_SYMTAB:
                continue
            symoff, count, stroff, strsize = struct.unpack_from("<4I", raw, at + 8)
            strings = raw[stroff : stroff + strsize]
            for strx, kind, _, _, value in struct.iter_unpack("<IBBHQ", raw[symoff : symoff + 16 * count]):
                if kind & N_STAB or not kind & N_TYPE:  # debugger entry, or undefined
                    continue
                name = strings[strx : strings.index(b"\0", strx)].decode()
                if name:
                    found.append((value, name))
        for value, name in sorted(found):
            syms[name] = value
            addr2sym.setdefault(value, []).append(name)
    return syms, addr2sym


LC_DYLD_CHAINED_FIXUPS = 0x80000034
DYLD_CHAINED_PTR_ARM64E_KERNEL = 7
DYLD_CHAINED_PTR_64_KERNEL_CACHE = 8


def chained_pointer_format(raw: bytes) -> int | None:
    """Pointer format from LC_DYLD_CHAINED_FIXUPS, or None if the image has no chained fixups."""
    ncmds = struct.unpack_from("<I", raw, 16)[0]
    p = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", raw, p)
        if cmd == LC_DYLD_CHAINED_FIXUPS:
            fixups_off = struct.unpack_from("<I", raw, p + 8)[0]
            starts = fixups_off + struct.unpack_from("<I", raw, fixups_off + 4)[0]
            seg_count = struct.unpack_from("<I", raw, starts)[0]
            formats = {struct.unpack_from("<H", raw, starts + so + 6)[0]
                       for so in struct.unpack_from(f"<{seg_count}I", raw, starts + 4) if so}
            if len(formats) != 1:
                raise RuntimeError(f"Expected one chained pointer format, found {sorted(formats)}")
            fmt = formats.pop()
            if fmt not in (DYLD_CHAINED_PTR_ARM64E_KERNEL, DYLD_CHAINED_PTR_64_KERNEL_CACHE):
                raise RuntimeError(f"Unsupported chained pointer format {fmt}")
            return fmt
        p += size
    return None


def decode_chained_ptr(val: int, fmt: int | None) -> int:
    """VA of a chained-fixup rebase (targets are offsets from the kernelcache base); 0 stays 0."""
    if fmt is None or val == 0 or (val >> 40) == 0xFFFFFE:
        return val
    if fmt == DYLD_CHAINED_PTR_64_KERNEL_CACHE:
        return VIRT_BASE + (val & 0x3FFFFFFF)
    if val >> 63:  # ARM64E_KERNEL auth rebase
        return VIRT_BASE + (val & 0xFFFFFFFF)
    return VIRT_BASE + (val & ((1 << 43) - 1))


def vtable_slots(raw: bytes, base_addr: int, max_slots: int = 800) -> list[int]:
    fmt = chained_pointer_format(raw)
    off = base_addr - VIRT_BASE + 16  # skip offset-to-top + RTTI
    slots: list[int] = []
    for i in range(max_slots):
        val = decode_chained_ptr(struct.unpack_from("<Q", raw, off + i * 8)[0], fmt)
        if i > 5 and (val == 0 or val < 0xfffffe0007000000):
            break
        slots.append(val)
    return slots


def find_slot(slots: list[int], addr2sym: dict[int, list[str]], substr: str) -> int:
    for idx, val in enumerate(slots):
        for name in addr2sym.get(val, ()):
            if substr in name:
                return idx
    raise RuntimeError(f"Could not find vtable slot matching {substr!r}")


def find_slot_exact(slots: list[int], addr2sym: dict[int, list[str]], name: str) -> int:
    for idx, val in enumerate(slots):
        if name in addr2sym.get(val, ()):
            return idx
    raise RuntimeError(f"Could not find vtable slot {name!r}")


def find_slot_with_fallback(
    base_slots: list[int],
    concrete_slots: list[int],
    addr2sym: dict[int, list[str]],
    pure_va: int,
    substr: str,
) -> int:
    """Resolve a vtable slot from an abstract base class, falling back to a concrete subclass
    for pure-virtual entries (___cxa_pure_virtual)."""
    limit = min(len(base_slots), len(concrete_slots))
    matches: list[tuple[int, str]] = []
    for idx in range(limit):
        val = concrete_slots[idx] if base_slots[idx] == pure_va else base_slots[idx]
        for name in addr2sym.get(val, ()):
            if substr in name:
                matches.append((idx, name))
                break
    if not matches:
        raise RuntimeError(f"Could not find vtable slot matching {substr!r} (with concrete fallback)")
    if len(matches) != 1:
        raise RuntimeError(f"Ambiguous vtable slot match for {substr!r}: {matches}")
    return matches[0][0]


def find_slot_cross_checked(
    base_slots: list[int],
    concrete_slots: list[int],
    syms: dict[str, int],
    base_sym: str,
    concrete_sym: str,
) -> int:
    """Resolve a vtable slot by verifying that the concrete override sits at a unique index
    whose base vtable entry holds the expected base-class method."""
    if base_sym not in syms or concrete_sym not in syms:
        raise RuntimeError(f"Missing symbols for cross-check: {base_sym}, {concrete_sym}")
    base_va = syms[base_sym]
    concrete_va = syms[concrete_sym]
    ib = [i for i, v in enumerate(base_slots) if v == base_va]
    ic = [i for i, v in enumerate(concrete_slots) if v == concrete_va]
    if len(ic) != 1 or ic[0] not in ib:
        raise RuntimeError(
            f"Vtable cross-check mismatch: {concrete_sym} at {ic}, {base_sym} at {ib}"
        )
    return ic[0]


def find_clock_initialize_calendar(raw: bytes) -> int:
    """Resolve XNU's unexported void clock_initialize_calendar(void) by locating
    the unique ADRP+ADD reference to the string "clock_initialize_calendar" and
    walking back to its PACIBSP prologue."""
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", raw, 0)
    if magic != 0xFEEDFACF:
        raise RuntimeError("Invalid Mach-O magic while resolving clock_initialize_calendar")
    segs = []
    p = 32
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from("<2I", raw, p)
        if cmd == 0x19:
            sn, va, vs, fo, fs = struct.unpack_from("<16s4Q", raw, p + 8)
            segs.append((va, vs, fo, fs, sn.rstrip(b"\0").decode("latin1")))
        p += csz

    needle = b"clock_initialize_calendar\x00"
    str_off = raw.find(needle)
    if str_off < 0:
        raise RuntimeError("String 'clock_initialize_calendar' not found in kernelcache")
    str_va = None
    for va0, vs, fo, fs, _ in segs:
        if fo <= str_off < fo + fs:
            str_va = va0 + (str_off - fo)
            break
    if str_va is None:
        raise RuntimeError("Failed to map 'clock_initialize_calendar' string offset to VA")

    str_page = str_va & ~0xFFF
    str_pageoff = str_va & 0xFFF
    matches = []
    for va0, vs, fo, fs, sn in segs:
        if "TEXT_EXEC" not in sn:
            continue
        chunk = raw[fo : fo + fs]
        for off in range(0, len(chunk) - 4, 4):
            i0 = struct.unpack_from("<I", chunk, off)[0]
            if (i0 & 0x9F000000) != 0x90000000:
                continue
            rd = i0 & 0x1F
            immhi = (i0 >> 5) & 0x7FFFF
            immlo = (i0 >> 29) & 0x3
            imm = (immhi << 2) | immlo
            if imm & (1 << 20):
                imm -= 1 << 21
            pc = va0 + off
            if ((pc & ~0xFFF) + (imm << 12)) != str_page:
                continue
            i1 = struct.unpack_from("<I", chunk, off + 4)[0]
            if (i1 & 0xFFC00000) == 0x91000000:
                rn = (i1 >> 5) & 0x1F
                imm12 = (i1 >> 10) & 0xFFF
                if rn == rd and imm12 == str_pageoff:
                    for back in range(4, 0x140, 4):
                        if off - back < 0:
                            break
                        w = struct.unpack_from("<I", chunk, off - back)[0]
                        if w == 0xD503237F:
                            matches.append(pc - back)
                            break
    if len(matches) != 1:
        raise RuntimeError(f"Expected 1 clock_initialize_calendar match, found {len(matches)}: {[hex(m) for m in matches]}")
    return matches[0]


SET_SPEC_CALLERS = (
    "__ZN12IODMACommand21initWithSpecificationEPFbPS_NS_9Segment64EPvjEPKNS_14SegmentOptionsEjP8IOMapperS2_",
    "__ZN12IODMACommand24prepareWithSpecificationEPFbPS_NS_9Segment64EPvjEPKNS_14SegmentOptionsEjP8IOMapperyybb",
)


def first_bl_target(raw: bytes, func_va: int, max_bytes: int = 0x100) -> int | None:
    for off in range(0, max_bytes, 4):
        w = struct.unpack_from("<I", raw, func_va - VIRT_BASE + off)[0]
        if (w & 0xFC000000) == 0x94000000:
            imm = w & 0x3FFFFFF
            if imm & (1 << 25):
                imm -= 1 << 26
            return func_va + off + (imm << 2)
    return None


def find_iodmacommand_set_specification(raw: bytes, syms: dict[str, int]) -> int:
    """IODMACommand::setSpecification has no symbol. Both exported SegmentOptions entry points call it
    first; require that they agree."""
    targets = {first_bl_target(raw, syms[name]) for name in SET_SPEC_CALLERS}
    if len(targets) != 1 or None in targets:
        raise RuntimeError(f"IODMACommand::setSpecification not resolved: {targets}")
    target = targets.pop()
    assert target is not None
    return target


def find_io_map(raw: bytes, syms: dict[str, int]) -> int:
    """Resolve XNU unexported io_map(phys_addr, size, flags, prot, unmappable) from _ml_io_map.

    In macOS 27.2.1 (vma2), _ml_io_map is a 4-instruction tail-branch wrapper:
        mov w2, #7   (VM_WIMG_IO)
        mov w3, #3   (VM_PROT_READ | VM_PROT_WRITE)
        mov w4, #0   (unmappable = false)
        b   io_map
    """
    entry_va = syms["_ml_io_map"]
    off = entry_va - VIRT_BASE
    w0, w1, w2, w3 = struct.unpack_from("<IIII", raw, off)
    if (w0, w1, w2) != (0x528000E2, 0x52800063, 0x52800004) or (w3 & 0xFC000000) != 0x14000000:
        raise RuntimeError(
            f"Unexpected _ml_io_map wrapper at {entry_va:#x}: {w0:#x} {w1:#x} {w2:#x} {w3:#x}"
        )
    imm = w3 & 0x3FFFFFF
    if imm & (1 << 25):
        imm -= 1 << 26
    target = entry_va + 12 + (imm << 2)
    prologue = struct.unpack_from("<I", raw, target - VIRT_BASE)[0]
    if prologue != 0xD503237F:  # pacibsp
        raise RuntimeError(f"Unexpected io_map prologue at {target:#x}: {prologue:#x}")
    return target


def find_oskext_s_kext_lock(raw: bytes, syms: dict[str, int]) -> int:
    """Resolve XNU's unexported OSKext::sKextLock pointer global dynamically.

    _OSKextLoadKextWithIdentifier tail-branches to OSKext::loadKextWithIdentifier(const char*, ...),
    which calls OSKext::loadKextWithIdentifier(OSString*, ...). That function loads OSKext::sKextLock
    via ADRP + LDR x0, [xR, #imm] immediately before calling _IORecursiveLockLock.
    """
    entry_va = syms["_OSKextLoadKextWithIdentifier"]
    lock_va = syms["_IORecursiveLockLock"]

    # 1. Follow unconditional tail branch B from _OSKextLoadKextWithIdentifier.
    wrapper_va = None
    for off in range(0, 0x40, 4):
        w = struct.unpack_from("<I", raw, entry_va - VIRT_BASE + off)[0]
        if (w & 0xFC000000) == 0x14000000:
            imm = w & 0x3FFFFFF
            if imm & (1 << 25):
                imm -= 1 << 26
            wrapper_va = entry_va + off + (imm << 2)
            break
    if wrapper_va is None:
        raise RuntimeError("Could not find tail branch in _OSKextLoadKextWithIdentifier")

    # 2. Follow first direct BL to OSKext::loadKextWithIdentifier(OSString*, ...).
    inner_va = first_bl_target(raw, wrapper_va, max_bytes=0x100)
    if inner_va is None:
        raise RuntimeError(f"Could not find inner loadKextWithIdentifier BL from {wrapper_va:#x}")

    # 3. Find first BL _IORecursiveLockLock and decode preceding ADRP + LDR x0.
    inner_off = inner_va - VIRT_BASE
    for off in range(8, 0x100, 4):
        w = struct.unpack_from("<I", raw, inner_off + off)[0]
        if (w & 0xFC000000) != 0x94000000:
            continue
        imm = w & 0x3FFFFFF
        if imm & (1 << 25):
            imm -= 1 << 26
        if inner_va + off + (imm << 2) != lock_va:
            continue

        i_ldr = struct.unpack_from("<I", raw, inner_off + off - 4)[0]
        i_adrp = struct.unpack_from("<I", raw, inner_off + off - 8)[0]
        if (i_ldr & 0xFFC0001F) != 0xF9400000 or (i_adrp & 0x9F000000) != 0x90000000:
            continue
        rn = (i_ldr >> 5) & 0x1F
        rd = i_adrp & 0x1F
        if rn != rd:
            continue
        immhi = (i_adrp >> 5) & 0x7FFFF
        immlo = (i_adrp >> 29) & 0x3
        page_imm = (immhi << 2) | immlo
        if page_imm & (1 << 20):
            page_imm -= 1 << 21
        adrp_pc = inner_va + off - 8
        page = (adrp_pc & ~0xFFF) + (page_imm << 12)
        ldr_off = ((i_ldr >> 10) & 0xFFF) << 3
        addr = page + ldr_off
        if (addr & 7) != 0:
            raise RuntimeError(f"Resolved unaligned OSKext::sKextLock address {addr:#x}")
        return addr

    raise RuntimeError(f"Could not resolve OSKext::sKextLock in {inner_va:#x}")


def find_sysctl_hv_vmm_present(raw: bytes, syms: dict[str, int]) -> int:
    """Resolve XNU's sysctl_hv_vmm_present handler dynamically from the kernelcache.

    Uses the symbol table if present; otherwise locates the sysctl_oid entry whose
    oid_name pointer targets "hv_vmm_present\0" and reads its adjacent oid_handler field.
    """
    if "_sysctl_hv_vmm_present" in syms:
        return syms["_sysctl_hv_vmm_present"]

    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", raw, 0)
    if magic != 0xFEEDFACF:
        raise RuntimeError("Invalid Mach-O magic while resolving sysctl_hv_vmm_present")
    segs = []
    p = 32
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from("<2I", raw, p)
        if cmd == 0x19:
            sn, va, vs, fo, fs = struct.unpack_from("<16s4Q", raw, p + 8)
            segs.append((va, vs, fo, fs, sn.rstrip(b"\0").decode("latin1")))
        p += csz

    needle = b"hv_vmm_present\x00"
    str_vas: set[int] = set()
    search_from = 0
    while True:
        str_off = raw.find(needle, search_from)
        if str_off < 0:
            break
        search_from = str_off + 1
        if str_off > 0 and raw[str_off - 1] != 0:
            continue
        for va0, _vs, fo, fs, _sn in segs:
            if fo <= str_off < fo + fs:
                str_vas.add(va0 + (str_off - fo))
                break
    if not str_vas:
        raise RuntimeError("String 'hv_vmm_present' not found in kernelcache")

    def va_to_exec_off(va: int) -> int | None:
        for va0, _vs, fo, fs, sn in segs:
            if "TEXT_EXEC" in sn and va0 <= va < va0 + fs:
                return fo + (va - va0)
        return None

    fmt = chained_pointer_format(raw)
    candidates: set[int] = set()
    for _va0, _vs, fo, fs, sn in segs:
        if "DATA" not in sn:
            continue
        for off in range(fo, fo + fs - 16, 8):
            name_ptr = decode_chained_ptr(struct.unpack_from("<Q", raw, off)[0], fmt)
            if name_ptr not in str_vas:
                continue
            handler_va = decode_chained_ptr(struct.unpack_from("<Q", raw, off + 8)[0], fmt)
            exec_off = va_to_exec_off(handler_va)
            if exec_off is None or exec_off + 4 > len(raw):
                continue
            insn = struct.unpack_from("<I", raw, exec_off)[0]
            if insn in (0xD503237F, 0xD503245F):  # PACIBSP or BTI c
                candidates.add(handler_va)

    if len(candidates) != 1:
        raise RuntimeError(f"Expected unique sysctl_hv_vmm_present handler, found {sorted(hex(c) for c in candidates)}")
    return candidates.pop()


def find_nvram_dirty_flag(raw: bytes, syms: dict[str, int]) -> tuple[int, int]:
    """Offsets of IODTNVRAM's format handler pointer and of that handler's "changed since the last sync" byte.

    registerNVRAMController, IODTNVRAM's first own virtual method, starts by loading the handler: the first
    LDR Xt, [X0, #imm]. The CHRP handler, the one malum_pack.py's bank selects, begins a sync with:
    LDR X, [this, #controller]; CBZ X; LDRB W, [this, #dirty]; TBZ W, #0. The V3 handler does not.
    """
    ios = vtable_slots(raw, syms["__ZTV9IOService"])
    register = vtable_slots(raw, syms["__ZTV9IODTNVRAM"])[len(ios)] - VIRT_BASE
    words = struct.unpack_from("<8I", raw, register)
    handler = [((w >> 10) & 0xFFF) * 8 for w in words if w & 0xFFC003E0 == 0xF9400000]
    if not handler:
        raise RuntimeError("IODTNVRAM::registerNVRAMController does not load its format handler")
    found = []
    code = struct.unpack_from("<16384I", raw, register)
    for i in range(len(code) - 3):
        a, b, c, d = code[i:i + 4]
        if (a & 0xFFC00000 == 0xF9400000 and b & 0xFF00001F == 0xB4000000 | a & 0x1F and
                c & 0xFFC00000 == 0x39400000 and c & 0x3E0 == a & 0x3E0 and c & 0x3E0 != 0x3E0 and
                d & 0xFFF8001F == 0x36000000 | c & 0x1F):
            found.append(c >> 10 & 0xFFF)
    if len(found) != 1:
        raise RuntimeError(f"expected one NVRAM sync preamble, found dirty flag offsets {found}")
    return handler[0], found[0]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kc", type=Path, default=Path(os.environ.get("MALUM_KC_REF", "build/work/vma2_arm64.img")))
    ap.add_argument("--synthetic", action="store_true", help="Emit deterministic synthetic KPI stubs/slots for host/CI compile checks without proprietary kernelcache")
    ap.add_argument("--out-dir", type=Path, required=True)
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    if args.synthetic:
        # Deterministic synthetic KPI addresses & placeholder vtable slots so CI and
        # contributors can cross-compile all freestanding C++20 drivers with -Werror
        # without requiring any proprietary Apple kernelcache binary.
        ld_lines = ["/* MALUM_SYNTHETIC_KPI_DO_NOT_DEPLOY — CI/host -Werror verification only */"]
        base_addr = 0xfffffe0007100000
        for idx, (ld_name, _macho_name) in enumerate(REQUIRED_KPIS):
            ld_lines.append(f"PROVIDE({ld_name} = {base_addr + idx * 0x100:#018x});")
        ld_lines.append("PROVIDE(kpi_clock_initialize_calendar = 0xfffffe00071f0000);")
        ld_lines.append("PROVIDE(kpi_IODMACommand_setSpecification = 0xfffffe00071f0100);")
        ld_lines.append("PROVIDE(kpi_OSKext_sKextLock = 0xfffffe00071f0200);")
        ld_lines.append("PROVIDE(kpi_io_map = 0xfffffe00071f0300);")
        (args.out_dir / "vma2_kpi_addrs.ld").write_text("\n".join(ld_lines) + "\n")

        synth_slots = [
            ("kVtableSlotsOSMetaClass", 30), ("kVtableSlotsIOService", 272),
            ("kVtableSlotsIOBlockStorageDevice", 326), ("kVtableSlotsIOUserClient", 306),
            ("kVtableSlotsIOAccelerator", 320), ("kVtableSlotsIOGPU", 350),
            ("kVtableSlotsIOMobileFramebuffer", 320), ("kVtableSlotsIOMobileFramebufferLegacy", 330),
            ("kVtableSlotsIOEthernetInterface", 310), ("kVtableSlotsIOHIDDevice", 334),
            ("kVtableSlotsAppleSMC", 311), ("kVtableSlotsIOHIDEventService", 326),
            ("kVtableSlotsIORS232SerialStreamSync", 301),
            ("kVtableSlotsIOAudioDevice", 330), ("kVtableSlotsIOAudioEngine", 390),
            ("kVtableSlotsIO80211Controller", 471), ("kVtableSlotsIO80211InfraProtocol", 684),
            ("kSlotDtorD1", 0), ("kSlotDtorD0", 1), ("kSlotGetMetaClass", 7),
            ("kSlotFree", 22), ("kSlotConfigureReport", 137), ("kSlotUpdateReport", 138),
            ("kSlotStart", 190), ("kSlotStop", 191), ("kSlotCallPlatformFunction", 221),
            ("kSlotGetAggressiveness", 255),
            ("kSlotMatchPropertyTableScore", 205), ("kSlotMatchPropertyTable", 206),
            ("kSlotNewUserClient5", 244), ("kSlotNewUserClient4", 245),
            ("kSlotMetaClassAlloc", 11), ("kSlotUCExternalMethod", 295),
            ("kSlotUCInitWithTask4", 279), ("kSlotUCClientClose", 285),
            ("kSlotUCRegisterNotificationPort", 295),
            ("kSlotUCClientMemoryForType", 291),
            ("kSlotBlkDoEjectMedia", 283), ("kSlotBlkDoFormatMedia", 284),
            ("kSlotBlkDoGetFormatCapacities", 285), ("kSlotBlkDoLockUnlockMedia", 286),
            ("kSlotBlkDoSynchronizeCache", 287), ("kSlotBlkGetVendorString", 288),
            ("kSlotBlkGetProductString", 289), ("kSlotBlkGetRevisionString", 290),
            ("kSlotBlkGetAdditionalInfo", 291), ("kSlotBlkReportBlockSize", 292),
            ("kSlotBlkReportEjectability", 293), ("kSlotBlkReportLockability", 294),
            ("kSlotBlkReportMaxValidBlock", 295), ("kSlotBlkReportMediaState", 296),
            ("kSlotBlkReportPollRequirements", 297), ("kSlotBlkReportRemovability", 298),
            ("kSlotBlkReportWriteProtection", 299), ("kSlotBlkGetWriteCacheState", 300),
            ("kSlotBlkSetWriteCacheState", 301), ("kSlotBlkDoAsyncReadWrite", 302),
            ("kSlotBlkDoDiscard", 293), ("kSlotBlkDoUnmap", 294),
            ("kSlotBlkDoSynchronize", 303),
            ("kSlotEthIsPrimary", 272), ("kSlotEthIsRegistered", 273),
            ("kSlotEthGetController", 274), ("kSlotEthGetNamePrefix", 275),
            ("kSlotEthGetUnitNumber", 276), ("kSlotEthGetIfnet", 277),
            ("kSlotSerializeProperties", 99),
            ("kSlotMfbDisplayWidth", 272), ("kSlotMfbDisplayHeight", 273),
            ("kSlotMfbGetDisplaySize", 274), ("kSlotMfbGetFramebufferId", 275),
            ("kSlotHidNewTransportString", 275), ("kSlotHidNewManufacturerString", 276),
            ("kSlotHidNewProductString", 277), ("kSlotHidNewVendorIDNumber", 278),
            ("kSlotHidNewProductIDNumber", 279), ("kSlotHidNewPrimaryUsageNumber", 282),
            ("kSlotHidNewPrimaryUsagePageNumber", 283), ("kSlotHidNewReportDescriptor", 284),
            ("kSlotHidSetReport", 287), ("kSlotHidSetReportAsync", 298),
            ("kSlotHidSvcHandleStart", 272), ("kSlotHidSvcGetPrimaryUsagePage", 303),
            ("kSlotHidSvcGetPrimaryUsage", 304), ("kSlotHidSvcCopyEvent", 305),
            ("kSlotHidSvcGetWorkLoop", 215),
            ("kVtableSlotsIORTC", 288),
            ("kVtableSlotsIONVRAMController", 277), ("kSlotNvramSync", 272),
            ("kSlotNvramRead", 275), ("kSlotNvramWrite", 276),
            ("kNvramFormatOffset", 152), ("kNvramDirtyOffset", 20),
            ("kSlotRtcGetGMTTimeOfDay", 272), ("kSlotRtcSetGMTTimeOfDay", 273),
            ("kSlotRtcGetUTCTimeOfDay", 274), ("kSlotRtcSetUTCTimeOfDay", 275),
            ("kSlotRtcSetAlarmEnable", 276),
            ("kSlotSerAttach", 212), ("kSlotSerAcquirePort", 272), ("kSlotSerReleasePort", 273),
            ("kSlotSerSetState", 274), ("kSlotSerGetState", 275), ("kSlotSerWatchState", 276),
            ("kSlotSerNextEvent", 277), ("kSlotSerExecuteEvent", 278), ("kSlotSerRequestEvent", 279),
            ("kSlotSerEnqueueEvent", 280), ("kSlotSerDequeueEvent", 281),
            ("kSlotSerEnqueueData", 282), ("kSlotSerDequeueData", 283),
            ("kSlotAudioDeviceInitHardware", 304),
            ("kSlotAudioFormatExtended", 272), ("kSlotAudioErase", 277),
            ("kSlotAudioEngineInitHardware", 322), ("kSlotAudioStartEngine", 338),
            ("kSlotAudioStopEngine", 339), ("kSlotAudioClip", 351),
            ("kSlotAudioFormat", 357), ("kSlotAudioStartClient", 384),
            ("kSlotAudioIncrementClients", 386),
            ("kSlotAudioCurrentFrame", 333), ("kSlotAudioHiRes", 389),
            ("kSlotWifiCtlGetMeta", 7), ("kSlotWifiCtlWorkLoop", 215),
            ("kSlotWifiCtlCreateWorkLoop", 312), ("kSlotWifiCtlMac", 362),
            ("kSlotWifiCtlProhibit", 400), ("kSlotWifiCtlCreateWorkQueue", 401),
            ("kSlotWifiCtlWorkQueue", 403), ("kSlotWifiCtlCardSpecific", 409),
            ("kSlotWifiCtlDriverVersion", 414), ("kSlotWifiCtlHardwareVersion", 415),
            ("kSlotWifiCtlCapabilities", 416), ("kSlotWifiCtlGetPower", 417),
            ("kSlotWifiCtlSetPower", 418), ("kSlotWifiCtlGetCountry", 419),
            ("kSlotWifiCtlSetCountry", 420), ("kSlotWifiCtlDebugInfo", 421),
            ("kSlotWifiCtlLogger", 430), ("kSlotWifiCtlFaultReporter", 438),
            ("kSlotWifiStaGetMeta", 7), ("kSlotWifiStaWorkLoop", 215),
            ("kSlotWifiStaProhibit", 421), ("kSlotWifiStaLogger", 429),
            ("kSlotWifiStaRxCompletion", 442), ("kSlotWifiStaTxCompletion", 443),
            ("kSlotWifiStaTxSubmission", 444), ("kSlotWifiStaTxPool", 445),
            ("kSlotWifiStaRxPool", 446), ("kSlotWifiStaTxQueueCount", 449),
            ("kSlotWifiStaSetMacAddress", 483), ("kSlotWifiStaChannel", 484),
            ("kSlotWifiStaRate", 487), ("kSlotWifiStaOpMode", 488),
            ("kSlotWifiStaRSSI", 489), ("kSlotWifiStaSupportedChannels", 490),
            ("kSlotWifiStaHwAddr", 524), ("kSlotWifiStaBssInfo", 537),
            ("kSlotWifiStaTrafficCounters", 538), ("kSlotWifiStaSetKey", 562),
            ("kSlotWifiStaBssBlacklist", 598), ("kSlotWifiStaLeaveNetwork", 603),
            ("kSlotWifiStaScanAbort", 609), ("kSlotWifiStaJoinAbort", 612),
            ("kSlotWifiStaScan", 614), ("kSlotWifiStaAssociate", 615),
            ("kSlotWifiStaLinkUpDone", 617),
            ("kSlotWifiFaultRegisterCallbacks", 40), ("kSlotWifiFaultUnregisterCallbacks", 41),
            ("kSlotInitDict", 70),
            ("kSlotGetWorkLoop", 215),
            ("kSlotMfbStartHardware", 409),
            ("kSlotMfbStopHardwareGated", 410),
            ("kSlotMfbSwapBeginGated", 411),
            ("kSlotMfbSwapCompleteGated", 416),
            ("kSlotMfbVerifySwap", 417),
            ("kSlotMfbDoPowerStateChangeGated", 419),
            ("kSlotMfbSetNotifyTagMaskGated", 318),
            ("kSlotMfbSupportedFrameInfo", 320),
            ("kSlotMfbFactoryPortal", 361),
            ("kSlotMfbExecFactoryConfigs", 362),
            ("kSlotMfbSetFrameInfoNotifState", 428),
            ("kSlotMfbDoSwapInfoNotify", 429),
            ("kSlotMfbNotifySwapDone", 462),
            ("kSlotMfbNotifyCrcReady", 463),
            ("kSlotMfbAreTimingsEnabled", 470),
            ("kSlotMfbSwapLayerMap", 472),
            ("kSlotMfbSurfaceLayerMap", 473),
            ("kSlotMfbSurfaceLayerUnmap", 474),
            ("kSlotMfbDropAbortedSwaps", 431),
            ("kSlotMfbDropObsoleteSwaps", 433),
            ("kSlotMfbDropSwap", 434),
            ("kSlotMfbDropNoOpSwaps", 435),
            ("kSlotMfbDropDummySwaps", 436),
            ("kSlotMfbPowerstateNotify", 322),
            ("kSlotMfbGetDotPitch", 294),
            ("kSlotMfbGetProtectionOptions", 301),
            ("kSlotAvTimingSetColorElements", 52),
            ("kSlotMfbSetDigitalOutMode", 291),
            ("kSlotMfbHotPlugNotify", 382),
            ("kSlotMdGetPhysicalSegment", 43), ("kSlotMdGetLength", 62),
        ]
        hpp_lines = [
            "#pragma once",
            "/* MALUM_SYNTHETIC_KPI_DO_NOT_DEPLOY — CI/host -Werror verification only */",
            "#include <stdint.h>",
            "",
            "namespace malum::kpi {",
            "inline constexpr bool kMalumSyntheticKpiBuild = true;",
        ]
        for name, val in synth_slots:
            hpp_lines.append(f"inline constexpr uint32_t {name} = {val}u;")
        hpp_lines.append("}  // namespace malum::kpi")
        (args.out_dir / "vma2_kpi_slots.hpp").write_text("\n".join(hpp_lines) + "\n")
        print(f"[KPI-GEN] Generated {len(REQUIRED_KPIS)} synthetic KPIs & {len(synth_slots)} vtable slots")
        return

    syms, addr2sym = load_symbols(args.kc)
    raw = args.kc.read_bytes()

    # 1. Emit linker PROVIDE() bindings
    ld_lines = [
        "/* Auto-generated by gen_vma2_kpi.py from vma2_arm64.img -- DO NOT EDIT */",
    ]
    for ld_name, macho_name in REQUIRED_KPIS:
        if macho_name not in syms:
            raise RuntimeError(f"Missing required KPI symbol in {args.kc}: {macho_name}")
        ld_lines.append(f"PROVIDE({ld_name} = {syms[macho_name]:#018x});")
    clk_init_cal = find_clock_initialize_calendar(raw)
    ld_lines.append(f"PROVIDE(kpi_clock_initialize_calendar = {clk_init_cal:#018x});")
    set_spec = find_iodmacommand_set_specification(raw, syms)
    ld_lines.append(f"PROVIDE(kpi_IODMACommand_setSpecification = {set_spec:#018x});")
    s_kext_lock = find_oskext_s_kext_lock(raw, syms)
    ld_lines.append(f"PROVIDE(kpi_OSKext_sKextLock = {s_kext_lock:#018x});")
    io_map_va = find_io_map(raw, syms)
    ld_lines.append(f"PROVIDE(kpi_io_map = {io_map_va:#018x});")
    (args.out_dir / "vma2_kpi_addrs.ld").write_text("\n".join(ld_lines) + "\n")

    # 2. Compute and verify exact vtable sizes & slot indices
    pure_va = syms["___cxa_pure_virtual"]
    vt_mc = vtable_slots(raw, syms["__ZTV11OSMetaClass"])
    vt_svc = vtable_slots(raw, syms["__ZTV9IOService"])
    vt_blk = vtable_slots(raw, syms["__ZTV20IOBlockStorageDevice"])
    vt_vblk = vtable_slots(raw, syms["__ZTV29AppleVirtIOBlockStorageDevice"])
    vt_uc = vtable_slots(raw, syms["__ZTV12IOUserClient"])
    vt_acc = vtable_slots(raw, syms["__ZTV13IOAccelerator"])
    vt_gpu = vtable_slots(raw, syms["__ZTV5IOGPU"])
    vt_mfb = vtable_slots(raw, syms["__ZTV19IOMobileFramebuffer"])
    vt_mfbl = vtable_slots(raw, syms["__ZTV25IOMobileFramebufferLegacy"])
    vt_eth = vtable_slots(raw, syms["__ZTV19IOEthernetInterface"])
    vt_hid = vtable_slots(raw, syms["__ZTV11IOHIDDevice"])
    vt_smc = vtable_slots(raw, syms["__ZTV8AppleSMC"])
    vt_hid_svc = vtable_slots(raw, syms["__ZTV17IOHIDEventService"])
    vt_avpb = vtable_slots(raw, syms["__ZTV27AppleVirtualPlatformButtons"])
    if len(vt_hid_svc) != len(vt_avpb):
        raise RuntimeError(
            f"IOHIDEventService has {len(vt_hid_svc)} slots, AppleVirtualPlatformButtons has {len(vt_avpb)}"
        )
    for idx, name in (
        (0, "__ZN17IOHIDEventServiceD1Ev"),
        (1, "__ZN17IOHIDEventServiceD0Ev"),
        (7, "__ZNK17IOHIDEventService12getMetaClassEv"),
    ):
        if name in syms and vt_hid_svc[idx] != syms[name]:
            raise RuntimeError(f"IOHIDEventService vtable slot {idx} is not {name}")
    vt_rtc = vtable_slots(raw, syms["__ZTV5IORTC"])
    vt_vrtc = vtable_slots(raw, syms["__ZTV23AppleVirtualPlatformRTC"])
    nv_format, nv_dirty = find_nvram_dirty_flag(raw, syms)
    vt_nvc = vtable_slots(raw, syms["__ZTV17IONVRAMController"])
    vt_vnvc = vtable_slots(raw, syms["__ZTV16AppleVirtIONVRAM"])  # read and write are pure virtual in the base
    vt_ser = vtable_slots(raw, syms["__ZTV23IORS232SerialStreamSync"])
    vt_aud_dev = vtable_slots(raw, syms["__ZTV13IOAudioDevice"])
    vt_aud_eng = vtable_slots(raw, syms["__ZTV13IOAudioEngine"])
    vt_usb_aud_eng = vtable_slots(raw, syms["__ZTV19AppleUSBAudioEngine"])
    vt_wifi_ctl = vtable_slots(raw, syms["__ZTV17IO80211Controller"])
    vt_wifi_ctl_ref = vtable_slots(raw, syms["__ZTV16AppleBCMWLANCore"])
    vt_wifi_sta = vtable_slots(raw, syms["__ZTV20IO80211InfraProtocol"])
    vt_wifi_sta_ref = vtable_slots(raw, syms["__ZTV28AppleBCMWLANSkywalkInterface"])
    vt_wifi_fault = vtable_slots(raw, syms["__ZTV20IO80211FaultReporter"])
    # Apple's paravirtual display: same slot layout as IOMobileFramebufferLegacy, with the pure virtuals filled in,
    # so every hook a concrete IOMobileFramebufferLegacy driver must provide can be found by name.
    vt_apd = vtable_slots(raw, syms["__ZTV20AppleParavirtDisplay"])
    vt_avt = vtable_slots(raw, syms["__ZTV22IOAVVideoTimingElement"])
    vt_gmd = vtable_slots(raw, syms["__ZTV25IOGeneralMemoryDescriptor"])

    slot_constants: list[tuple[str, int]] = [
        # Vtable slot counts (excluding the 2 header words)
        ("kVtableSlotsOSMetaClass", len(vt_mc)),
        ("kVtableSlotsIOService", len(vt_svc)),
        ("kVtableSlotsIOBlockStorageDevice", len(vt_blk)),
        ("kVtableSlotsIOUserClient", len(vt_uc)),
        ("kVtableSlotsIOAccelerator", len(vt_acc)),
        ("kVtableSlotsIOGPU", len(vt_gpu)),
        ("kVtableSlotsIOMobileFramebuffer", len(vt_mfb)),
        ("kVtableSlotsIOMobileFramebufferLegacy", len(vt_mfbl)),
        ("kVtableSlotsIOEthernetInterface", len(vt_eth)),
        ("kVtableSlotsIOHIDDevice", len(vt_hid)),
        ("kVtableSlotsAppleSMC", len(vt_smc)),
        ("kVtableSlotsIOHIDEventService", len(vt_hid_svc)),
        ("kVtableSlotsIORS232SerialStreamSync", len(vt_ser)),
        ("kVtableSlotsIOAudioDevice", len(vt_aud_dev)),
        ("kVtableSlotsIOAudioEngine", len(vt_aud_eng)),
        ("kVtableSlotsIO80211Controller", len(vt_wifi_ctl)),
        ("kVtableSlotsIO80211InfraProtocol", len(vt_wifi_sta)),
        # Common OSObject / IOService slots
        ("kSlotDtorD1", 0),
        ("kSlotDtorD0", 1),
        ("kSlotGetMetaClass", find_slot(vt_svc, addr2sym, "12getMetaClassEv")),
        ("kSlotFree", find_slot(vt_svc, addr2sym, "4freeEv")),
        ("kSlotConfigureReport", find_slot(vt_svc, addr2sym, "15configureReportEP19IOReportChannelListjPvS2_")),
        ("kSlotUpdateReport", find_slot(vt_svc, addr2sym, "12updateReportEP19IOReportChannelListjPvS2_")),
        ("kSlotStart", find_slot(vt_svc, addr2sym, "5startEPS_")),
        ("kSlotStop", find_slot(vt_svc, addr2sym, "4stopEPS_")),
        # IOService::callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *):
        # the halt/restart platform action entry point (shutdown_pi5.cpp).
        ("kSlotCallPlatformFunction", find_slot_exact(
            vt_svc, addr2sym, "__ZN9IOService20callPlatformFunctionEPK8OSSymbolbPvS3_S3_S3_")),
        ("kSlotGetAggressiveness", find_slot_exact(vt_svc, addr2sym, "__ZN9IOService17getAggressivenessEmPm")),
        ("kSlotMatchPropertyTableScore", find_slot_exact(vt_svc, addr2sym, "__ZN9IOService18matchPropertyTableEP12OSDictionaryPi")),
        ("kSlotMatchPropertyTable", find_slot_exact(vt_svc, addr2sym, "__ZN9IOService18matchPropertyTableEP12OSDictionary")),
        ("kSlotNewUserClient5", find_slot(vt_svc, addr2sym, "13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient")),
        ("kSlotNewUserClient4", find_slot(vt_svc, addr2sym, "13newUserClientEP4taskPvjPP12IOUserClient")),
        # OSMetaClass
        ("kSlotMetaClassAlloc", find_slot(vt_mc, addr2sym, "___cxa_pure_virtual")),
        # IOUserClient
        ("kSlotUCExternalMethod", find_slot(vt_uc, addr2sym, "14externalMethodE")),
        ("kSlotUCInitWithTask4", find_slot(vt_uc, addr2sym, "12initWithTaskEP4taskPvjP12OSDictionary")),
        ("kSlotUCClientClose", find_slot(vt_uc, addr2sym, "11clientCloseEv")),
        ("kSlotUCRegisterNotificationPort", find_slot(vt_uc, addr2sym, "24registerNotificationPortEP8ipc_portjj")),
        ("kSlotUCClientMemoryForType", find_slot(vt_uc, addr2sym, "19clientMemoryForTypeE")),
        # IOBlockStorageDevice (resolved from concrete AppleVirtIOBlockStorageDevice vtable)
        ("kSlotBlkDoEjectMedia", find_slot(vt_vblk, addr2sym, "12doEjectMediaEv")),
        ("kSlotBlkDoFormatMedia", find_slot(vt_vblk, addr2sym, "13doFormatMediaEy")),
        ("kSlotBlkDoGetFormatCapacities", find_slot(vt_vblk, addr2sym, "21doGetFormatCapacitiesEPyj")),
        ("kSlotBlkDoLockUnlockMedia", find_slot(vt_vblk, addr2sym, "17doLockUnlockMediaEb")),
        ("kSlotBlkDoSynchronizeCache", find_slot(vt_vblk, addr2sym, "18doSynchronizeCacheEv")),
        ("kSlotBlkGetVendorString", find_slot(vt_vblk, addr2sym, "15getVendorStringEv")),
        ("kSlotBlkGetProductString", find_slot(vt_vblk, addr2sym, "16getProductStringEv")),
        ("kSlotBlkGetRevisionString", find_slot(vt_vblk, addr2sym, "17getRevisionStringEv")),
        ("kSlotBlkGetAdditionalInfo", find_slot(vt_vblk, addr2sym, "29getAdditionalDeviceInfoStringEv")),
        ("kSlotBlkReportBlockSize", find_slot(vt_vblk, addr2sym, "15reportBlockSizeEPy")),
        ("kSlotBlkReportEjectability", find_slot(vt_vblk, addr2sym, "18reportEjectabilityEPb")),
        ("kSlotBlkReportLockability", find_slot(vt_vblk, addr2sym, "17reportLockabilityEPb")),
        ("kSlotBlkReportMaxValidBlock", find_slot(vt_vblk, addr2sym, "19reportMaxValidBlockEPy")),
        ("kSlotBlkReportMediaState", find_slot(vt_vblk, addr2sym, "16reportMediaStateEPbS0_")),
        ("kSlotBlkReportPollRequirements", find_slot(vt_vblk, addr2sym, "22reportPollRequirementsEPbS0_")),
        ("kSlotBlkReportRemovability", find_slot(vt_vblk, addr2sym, "18reportRemovabilityEPb")),
        ("kSlotBlkReportWriteProtection", find_slot(vt_vblk, addr2sym, "21reportWriteProtectionEPb")),
        ("kSlotBlkGetWriteCacheState", find_slot(vt_vblk, addr2sym, "18getWriteCacheStateEPb")),
        ("kSlotBlkSetWriteCacheState", find_slot(vt_vblk, addr2sym, "18setWriteCacheStateEb")),
        ("kSlotBlkDoAsyncReadWrite", find_slot(vt_vblk, addr2sym, "16doAsyncReadWriteE")),
        ("kSlotBlkDoDiscard", find_slot(vt_vblk, addr2sym, "9doDiscardEyy")),
        ("kSlotBlkDoUnmap", find_slot(vt_vblk, addr2sym, "7doUnmapEP26IOBlockStorageDeviceExtentjj")),
        ("kSlotBlkDoSynchronize", find_slot(vt_vblk, addr2sym, "13doSynchronizeEyyj")),
        # IOEthernetInterface (for IOTimeSyncClockManager PTP ClockID derivation)
        ("kSlotEthIsPrimary", find_slot(vt_eth, addr2sym, "18isPrimaryInterfaceEv")),
        ("kSlotEthIsRegistered", find_slot(vt_eth, addr2sym, "12isRegisteredEv")),
        ("kSlotEthGetController", find_slot(vt_eth, addr2sym, "13getControllerEv")),
        ("kSlotEthGetNamePrefix", find_slot(vt_eth, addr2sym, "13getNamePrefixEv")),
        ("kSlotEthGetUnitNumber", find_slot(vt_eth, addr2sym, "13getUnitNumberEv")),
        ("kSlotEthGetIfnet", find_slot(vt_eth, addr2sym, "8getIfnetEv")),
        # IORegistryEntry::serializeProperties (same slot in every IORegistryEntry subclass)
        ("kSlotSerializeProperties", find_slot(vt_eth, addr2sym, "19serializePropertiesEP11OSSerialize")),
        # IOMobileFramebufferLegacy display geometry & ID
        ("kSlotMfbDisplayWidth", find_slot(vt_mfbl, addr2sym, "13display_widthEv")),
        ("kSlotMfbDisplayHeight", find_slot(vt_mfbl, addr2sym, "14display_heightEv")),
        # IOHIDDevice metadata & report descriptor slots (RP1 USB 3.0 xHCI HID)
        ("kSlotHidNewTransportString", find_slot(vt_hid, addr2sym, "18newTransportStringEv")),
        ("kSlotHidNewManufacturerString", find_slot(vt_hid, addr2sym, "21newManufacturerStringEv")),
        ("kSlotHidNewProductString", find_slot(vt_hid, addr2sym, "16newProductStringEv")),
        ("kSlotHidNewVendorIDNumber", find_slot(vt_hid, addr2sym, "17newVendorIDNumberEv")),
        ("kSlotHidNewProductIDNumber", find_slot(vt_hid, addr2sym, "18newProductIDNumberEv")),
        ("kSlotHidNewPrimaryUsageNumber", find_slot(vt_hid, addr2sym, "21newPrimaryUsageNumberEv")),
        ("kSlotHidNewPrimaryUsagePageNumber", find_slot(vt_hid, addr2sym, "25newPrimaryUsagePageNumberEv")),
        ("kSlotHidNewReportDescriptor", find_slot(vt_hid, addr2sym, "25newPrimaryUsagePageNumberEv") + 1),
        ("kSlotHidSetReport", find_slot_exact(vt_hid, addr2sym,
                                              "__ZN11IOHIDDevice9setReportEP18IOMemoryDescriptor15IOHIDReportTypej")),
        ("kSlotHidSetReportAsync", find_slot_exact(
            vt_hid, addr2sym,
            "__ZN11IOHIDDevice9setReportEP18IOMemoryDescriptor15IOHIDReportTypejjP15IOHIDCompletion")),
        # IOHIDEventService (thermal sensors & power button, cross-checked against AppleVirtualPlatformButtons)
        ("kSlotHidSvcHandleStart", find_slot_cross_checked(
            vt_hid_svc, vt_avpb, syms,
            "__ZN17IOHIDEventService11handleStartEP9IOService",
            "__ZN27AppleVirtualPlatformButtons11handleStartEP9IOService")),
        ("kSlotHidSvcGetPrimaryUsagePage", find_slot_cross_checked(
            vt_hid_svc, vt_avpb, syms,
            "__ZN17IOHIDEventService19getPrimaryUsagePageEv",
            "__ZN27AppleVirtualPlatformButtons19getPrimaryUsagePageEv")),
        ("kSlotHidSvcGetPrimaryUsage", find_slot_cross_checked(
            vt_hid_svc, vt_avpb, syms,
            "__ZN17IOHIDEventService15getPrimaryUsageEv",
            "__ZN27AppleVirtualPlatformButtons15getPrimaryUsageEv")),
        ("kSlotHidSvcCopyEvent", find_slot_cross_checked(
            vt_hid_svc, vt_avpb, syms,
            "__ZN17IOHIDEventService9copyEventEjP10IOHIDEventj",
            "__ZN27AppleVirtualPlatformButtons9copyEventEjP10IOHIDEventj")),
        ("kSlotHidSvcGetWorkLoop", find_slot_cross_checked(
            vt_hid_svc, vt_avpb, syms,
            "__ZNK9IOService11getWorkLoopEv",
            "__ZNK27AppleVirtualPlatformButtons11getWorkLoopEv")),
        ("kSlotMfbGetDisplaySize", find_slot(vt_mfbl, addr2sym, "16get_display_sizeEPjS0_")),
        ("kSlotMfbGetFramebufferId", find_slot(vt_mfbl, addr2sym, "18get_framebuffer_idEv")),
        # IORTC (Raspberry Pi 5 DA9091 PMIC hardware RTC)
        ("kVtableSlotsIORTC", len(vt_rtc)),
        ("kVtableSlotsIONVRAMController", len(vt_nvc)),
        ("kSlotNvramSync", find_slot(vt_nvc, addr2sym, "17IONVRAMController4syncEv")),
        ("kSlotNvramRead", find_slot(vt_vnvc, addr2sym, "16AppleVirtIONVRAM4readEyPhy")),
        ("kSlotNvramWrite", find_slot(vt_vnvc, addr2sym, "16AppleVirtIONVRAM5writeEyPhy")),
        ("kNvramFormatOffset", nv_format),
        ("kNvramDirtyOffset", nv_dirty),
        ("kSlotRtcGetGMTTimeOfDay", find_slot(vt_vrtc, addr2sym, "15getGMTTimeOfDayEv")),
        ("kSlotRtcSetGMTTimeOfDay", find_slot(vt_vrtc, addr2sym, "15setGMTTimeOfDayEl")),
        ("kSlotRtcGetUTCTimeOfDay", find_slot(vt_rtc, addr2sym, "15getUTCTimeOfDayEPmPj")),
        ("kSlotRtcSetUTCTimeOfDay", find_slot(vt_rtc, addr2sym, "15setUTCTimeOfDayEmj")),
        ("kSlotRtcSetAlarmEnable", find_slot(vt_vrtc, addr2sym, "14setAlarmEnableEj")),
        # IORS232SerialStreamSync (PL011 UART0 & Bluetooth CYW43455 H4)
        ("kSlotSerAttach", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync6attachEP9IOService")),
        ("kSlotSerAcquirePort", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync11acquirePortEb")),
        ("kSlotSerReleasePort", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync11releasePortEv")),
        ("kSlotSerSetState", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync8setStateEjj")),
        ("kSlotSerGetState", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync8getStateEv")),
        ("kSlotSerWatchState", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync10watchStateEPjj")),
        ("kSlotSerNextEvent", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync9nextEventEv")),
        ("kSlotSerExecuteEvent", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync12executeEventEjj")),
        ("kSlotSerRequestEvent", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync12requestEventEjPj")),
        ("kSlotSerEnqueueEvent", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync12enqueueEventEjjb")),
        ("kSlotSerDequeueEvent", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync12dequeueEventEPjS0_b")),
        ("kSlotSerEnqueueData", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync11enqueueDataEPhjPjb")),
        ("kSlotSerDequeueData", find_slot_exact(vt_ser, addr2sym, "__ZN18IOSerialStreamSync11dequeueDataEPhjPjj")),
        # IOAudioDevice & IOAudioEngine (HDMI audio)
        ("kSlotAudioDeviceInitHardware",
         find_slot_exact(vt_aud_dev, addr2sym, "__ZN13IOAudioDevice12initHardwareEP9IOService")),
        ("kSlotAudioFormatExtended", find_slot_exact(
            vt_aud_eng, addr2sym,
            "__ZN13IOAudioEngine19performFormatChangeEP13IOAudioStreamPK20_IOAudioStreamFormat"
            "PK29_IOAudioStreamFormatExtensionPK18_IOAudioSampleRate")),
        ("kSlotAudioErase", find_slot_exact(
            vt_aud_eng, addr2sym,
            "__ZN13IOAudioEngine18eraseOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream")),
        ("kSlotAudioEngineInitHardware",
         find_slot_exact(vt_aud_eng, addr2sym, "__ZN13IOAudioEngine12initHardwareEP9IOService")),
        ("kSlotAudioStartEngine",
         find_slot_exact(vt_aud_eng, addr2sym, "__ZN13IOAudioEngine23performAudioEngineStartEv")),
        ("kSlotAudioStopEngine",
         find_slot_exact(vt_aud_eng, addr2sym, "__ZN13IOAudioEngine22performAudioEngineStopEv")),
        ("kSlotAudioClip", find_slot_exact(
            vt_aud_eng, addr2sym,
            "__ZN13IOAudioEngine17clipOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream")),
        ("kSlotAudioFormat", find_slot_exact(
            vt_aud_eng, addr2sym,
            "__ZN13IOAudioEngine19performFormatChangeEP13IOAudioStreamPK20_IOAudioStreamFormatPK18_IOAudioSampleRate")),
        ("kSlotAudioStartClient",
         find_slot_exact(vt_aud_eng, addr2sym, "__ZN13IOAudioEngine11startClientEP23IOAudioEngineUserClient")),
        ("kSlotAudioIncrementClients",
         find_slot_exact(vt_aud_eng, addr2sym, "__ZN13IOAudioEngine26incrementActiveUserClientsEv")),
        ("kSlotAudioCurrentFrame",
         find_slot_exact(vt_usb_aud_eng, addr2sym, "__ZN19AppleUSBAudioEngine21getCurrentSampleFrameEv")),
        ("kSlotAudioHiRes",
         find_slot_exact(vt_usb_aud_eng, addr2sym, "__ZN19AppleUSBAudioEngine33driverDesiresHiResSampleIntervalsEv")),
        # IO80211Controller (native macOS Wi-Fi, pure virtuals resolved against AppleBCMWLANCore)
        ("kSlotWifiCtlGetMeta", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "12getMetaClassEv")),
        ("kSlotWifiCtlWorkLoop", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "11getWorkLoopEv")),
        ("kSlotWifiCtlCreateWorkLoop", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "14createWorkLoopEv")),
        ("kSlotWifiCtlMac", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "18getHardwareAddressEP17IOEthernetAddress")),
        ("kSlotWifiCtlProhibit", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "19isCommandProhibitedE")),
        ("kSlotWifiCtlCreateWorkQueue", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "15createWorkQueueEv")),
        ("kSlotWifiCtlWorkQueue", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "12getWorkQueueEv")),
        ("kSlotWifiCtlCardSpecific", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "18handleCardSpecificE")),
        ("kSlotWifiCtlDriverVersion", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "17getDRIVER_VERSIONE")),
        ("kSlotWifiCtlHardwareVersion", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "19getHARDWARE_VERSIONE")),
        ("kSlotWifiCtlCapabilities", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "20getCARD_CAPABILITIESE")),
        ("kSlotWifiCtlGetPower", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "8getPOWERE")),
        ("kSlotWifiCtlSetPower", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "8setPOWERE")),
        ("kSlotWifiCtlGetCountry", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "15getCOUNTRY_CODEE")),
        ("kSlotWifiCtlSetCountry", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "15setCOUNTRY_CODEE")),
        ("kSlotWifiCtlDebugInfo", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "17setGET_DEBUG_INFOE")),
        ("kSlotWifiCtlLogger", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "9getLoggerEv")),
        ("kSlotWifiCtlFaultReporter", find_slot_with_fallback(vt_wifi_ctl, vt_wifi_ctl_ref, addr2sym, pure_va, "26getFaultReporterFromDriverEv")),
        # IO80211InfraProtocol (native macOS Wi-Fi station, pure virtuals resolved against AppleBCMWLANSkywalkInterface)
        ("kSlotWifiStaGetMeta", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "12getMetaClassEv")),
        ("kSlotWifiStaWorkLoop", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "11getWorkLoopEv")),
        ("kSlotWifiStaProhibit", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "19isCommandProhibitedE")),
        ("kSlotWifiStaLogger", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "9getLoggerEv")),
        ("kSlotWifiStaRxCompletion", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "14getRxCompQueueEv")),
        ("kSlotWifiStaTxCompletion", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "14getTxCompQueueEv")),
        ("kSlotWifiStaTxSubmission", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "13getTxSubQueueE")),
        ("kSlotWifiStaTxPool", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "15getTxPacketPoolEv")),
        ("kSlotWifiStaRxPool", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "15getRxPacketPoolEv")),
        ("kSlotWifiStaTxQueueCount", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "14getNumTxQueuesEv")),
        ("kSlotWifiStaSetMacAddress", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "13setMacAddressE")),
        ("kSlotWifiStaChannel", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "10getCHANNELE")),
        ("kSlotWifiStaRate", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "7getRATEE")),
        ("kSlotWifiStaOpMode", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "10getOP_MODEE")),
        ("kSlotWifiStaRSSI", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "7getRSSIE")),
        ("kSlotWifiStaSupportedChannels", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "21getSUPPORTED_CHANNELSE")),
        ("kSlotWifiStaHwAddr", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "10getHW_ADDRE")),
        ("kSlotWifiStaBssInfo", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "15getWCL_BSS_INFOE")),
        ("kSlotWifiStaTrafficCounters", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "23getWCL_TRAFFIC_COUNTERSE")),
        ("kSlotWifiStaSetKey", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "13setCIPHER_KEYE")),
        ("kSlotWifiStaBssBlacklist", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "16setBSS_BLACKLISTE")),
        ("kSlotWifiStaLeaveNetwork", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "20setWCL_LEAVE_NETWORKE")),
        ("kSlotWifiStaScanAbort", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "17setWCL_SCAN_ABORTE")),
        ("kSlotWifiStaJoinAbort", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "17setWCL_JOIN_ABORTE")),
        ("kSlotWifiStaScan", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "15setWCL_SCAN_REQE")),
        ("kSlotWifiStaAssociate", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "16setWCL_ASSOCIATEE")),
        ("kSlotWifiStaLinkUpDone", find_slot_with_fallback(vt_wifi_sta, vt_wifi_sta_ref, addr2sym, pure_va, "19setWCL_LINK_UP_DONEE")),
        # IO80211FaultReporter
        ("kSlotWifiFaultRegisterCallbacks", find_slot_exact(
            vt_wifi_fault, addr2sym,
            "__ZN20IO80211FaultReporter17registerCallbacksEPN15CCFaultReporter19register_callback_tEjP8OSObjectPKc")),
        ("kSlotWifiFaultUnregisterCallbacks", find_slot_exact(
            vt_wifi_fault, addr2sym,
            "__ZN20IO80211FaultReporter19unregisterCallbacksEP8OSObject")),
        # IOMobileFramebufferLegacy display driver hooks (iomfb_pi5.cpp)
        ("kSlotInitDict", find_slot(vt_mfbl, addr2sym, "4initEP12OSDictionary")),
        ("kSlotGetWorkLoop", find_slot(vt_mfbl, addr2sym, "11getWorkLoopEv")),
        ("kSlotMfbSetDigitalOutMode", find_slot(vt_mfbl, addr2sym, "20set_digital_out_modeEjj")),
        ("kSlotMfbHotPlugNotify", find_slot(vt_mfbl, addr2sym, "14hotPlug_notifyEy")),
        ("kSlotMfbStartHardware", find_slot(vt_apd, addr2sym, "14start_hardwareEv")),
        ("kSlotMfbStopHardwareGated", find_slot(vt_apd, addr2sym, "19stop_hardware_gatedEv")),
        ("kSlotMfbSwapBeginGated", find_slot(vt_apd, addr2sym, "16swap_begin_gatedEv")),
        ("kSlotMfbSwapCompleteGated", find_slot(vt_apd, addr2sym, "19swap_complete_gatedEv")),
        ("kSlotMfbVerifySwap", find_slot(vt_apd, addr2sym, "11verify_swapEP18IOMFBSwapIORequest")),
        ("kSlotMfbDoPowerStateChangeGated", find_slot(vt_apd, addr2sym, "27do_power_state_change_gatedEv")),
        ("kSlotMfbSetNotifyTagMaskGated", find_slot(vt_apd, addr2sym, "25set_notify_tag_mask_gated")),
        ("kSlotMfbSupportedFrameInfo", find_slot(vt_apd, addr2sym, "20supported_frame_info")),
        ("kSlotMfbFactoryPortal", find_slot(vt_apd, addr2sym, "14factory_portal")),
        ("kSlotMfbExecFactoryConfigs", find_slot(vt_apd, addr2sym, "34executeFactoryConfigurations_gated")),
        ("kSlotMfbSetFrameInfoNotifState", find_slot(vt_apd, addr2sym, "39set_frame_info_notification_state_gated")),
        ("kSlotMfbDoSwapInfoNotify", find_slot(vt_apd, addr2sym, "25do_swap_info_notify_gated")),
        ("kSlotMfbNotifySwapDone", find_slot(vt_apd, addr2sym, "22notify_swap_done_gated")),
        ("kSlotMfbNotifyCrcReady", find_slot(vt_apd, addr2sym, "22notify_crc_ready_gated")),
        ("kSlotMfbAreTimingsEnabled", find_slot(vt_apd, addr2sym, "19are_timings_enabled")),
        ("kSlotMfbSwapLayerMap", find_slot(vt_apd, addr2sym, "14swap_layer_map")),
        ("kSlotMfbSurfaceLayerMap", find_slot(vt_apd, addr2sym, "17surface_layer_map")),
        ("kSlotMfbSurfaceLayerUnmap", find_slot(vt_apd, addr2sym, "19surface_layer_unmap")),
        ("kSlotMfbDropAbortedSwaps", find_slot(vt_apd, addr2sym, "22dropAbortedSwaps_gated")),
        ("kSlotMfbDropObsoleteSwaps", find_slot(vt_apd, addr2sym, "23dropObsoleteSwaps_gated")),
        ("kSlotMfbDropSwap", find_slot(vt_apd, addr2sym, "14dropSwap_gated")),
        ("kSlotMfbDropNoOpSwaps", find_slot(vt_apd, addr2sym, "19dropNoOpSwaps_gated")),
        ("kSlotMfbDropDummySwaps", find_slot(vt_apd, addr2sym, "20dropDummySwaps_gated")),
        ("kSlotMfbPowerstateNotify", find_slot(vt_apd, addr2sym, "17powerstate_notifyEbb")),
        ("kSlotMfbGetDotPitch", find_slot(vt_apd, addr2sym, "13get_dot_pitchEPj")),
        ("kSlotMfbGetProtectionOptions", find_slot(vt_apd, addr2sym, "22get_protection_options")),
        ("kSlotAvTimingSetColorElements", find_slot(vt_avt, addr2sym, "16setColorElementsEP7OSArray")),
        # IOMemoryDescriptor (apple_usb.cpp incoherent-IO walk)
        ("kSlotMdGetPhysicalSegment", find_slot(vt_gmd, addr2sym, "18getPhysicalSegmentEyPyj")),
        ("kSlotMdGetLength", find_slot(vt_gmd, addr2sym, "18IOMemoryDescriptor9getLengthEv")),
    ]

    hpp_lines = [
        "#pragma once",
        "/* Auto-generated by gen_vma2_kpi.py from vma2_arm64.img -- DO NOT EDIT */",
        "#include <stdint.h>",
        "",
        "namespace malum::kpi {",
        "inline constexpr bool kMalumSyntheticKpiBuild = false;",
    ]
    for cname, val in slot_constants:
        hpp_lines.append(f"inline constexpr uint32_t {cname} = {val}u;")
    hpp_lines.append("}  // namespace malum::kpi")
    (args.out_dir / "vma2_kpi_slots.hpp").write_text("\n".join(hpp_lines) + "\n")

    print(
        f"[KPI-GEN] Resolved {len(REQUIRED_KPIS)} KPIs & {len(slot_constants)} vtable slots "
        f"(OSMetaClass={len(vt_mc)}, IOService={len(vt_svc)}, IOBlockStorageDevice={len(vt_blk)}, "
        f"IOUserClient={len(vt_uc)}, AppleSMC={len(vt_smc)}, IOHIDEventService={len(vt_hid_svc)}, "
        f"IOAudioEngine={len(vt_aud_eng)}, IO80211Controller={len(vt_wifi_ctl)}, "
        f"IO80211InfraProtocol={len(vt_wifi_sta)})"
    )


if __name__ == "__main__":
    main()
