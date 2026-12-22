/* tests/gsp_layout.c: gsp_abi.h against NVIDIA's own headers; it only has to compile (tests/gsp_check.sh, with a checkout
   of open-gpu-kernel-modules at the firmware's version). */
#include "core/core.h"
#include "gpu/gsp/gsp_static_config.h"
#include "gpu/gsp/gsp_init_args.h"
#include "gsp/gsp_fw_wpr_meta.h"
#include "gpu/gsp/kernel_gsp.h"
#include "vgpu/rpc.h"
#define RPC_STRUCTURES
#define RPC_GENERIC_UNION
#include "g_rpc-structures.h"
#undef RPC_STRUCTURES
#undef RPC_GENERIC_UNION
#define RPC_MESSAGE_STRUCTURES
#define RPC_MESSAGE_GENERIC_UNION
#include "g_rpc-message-header.h"
#undef RPC_MESSAGE_STRUCTURES
#undef RPC_MESSAGE_GENERIC_UNION
#include "gpu/gsp/message_queue_priv.h"
#include "gpu/fsp/kern_fsp_cot_payload.h"
#include "fsp/fsp_nvdm_format.h"
#include "gsp/gspifpub.h"
#include "libos_init_args.h"
#include "msgq/msgq_priv.h"
#include "rmRiscvUcode.h"
#include "ctrl/ctrl2080.h"
#include "ctrl/ctrl0080.h"
#include "ctrl/ctrl90f1.h"
#include "gpu/mem_mgr/virt_mem_allocator.h"
#include "mmu/gmmu_fmt.h"
#include "mem_mgr/gpu_vaspace.h"
#include "published/hopper/gh100/dev_mmu.h"
#include "published/blackwell/gb100/dev_vm.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrla06c.h"
#include "ctrl/ctrlc36f.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl9067.h"
#include "class/cl90f1.h"
#include "class/cla06c.h"
#include "class/clca6f.h"
#include "class/clcab5.h"
#include "class/clcec0.h"
#include "gpu/fifo/kernel_channel.h"
#include "published/blackwell/gb202/dev_vm.h"
#include "gsp.h"

#define SIZE(o, t) _Static_assert(sizeof(struct o) == sizeof(t), #o " is not as large as " #t)
#define F(o, a, t, b) _Static_assert(__builtin_offsetof(struct o, a) == __builtin_offsetof(t, b) && sizeof(((struct o *)0)->a) == sizeof(((t *)0)->b), #o "." #a " is not " #t "." #b)
#define V(a, b) _Static_assert((a) == (b), #a " is not " #b)

SIZE(gsp_wpr, GspFwWprMeta);
F(gsp_wpr, magic, GspFwWprMeta, magic); F(gsp_wpr, revision, GspFwWprMeta, revision); F(gsp_wpr, image, GspFwWprMeta, sysmemAddrOfRadix3Elf);
F(gsp_wpr, image_size, GspFwWprMeta, sizeOfRadix3Elf); F(gsp_wpr, boot, GspFwWprMeta, sysmemAddrOfBootloader); F(gsp_wpr, boot_size, GspFwWprMeta, sizeOfBootloader);
F(gsp_wpr, boot_code, GspFwWprMeta, bootloaderCodeOffset); F(gsp_wpr, boot_data, GspFwWprMeta, bootloaderDataOffset); F(gsp_wpr, boot_manifest, GspFwWprMeta, bootloaderManifestOffset);
F(gsp_wpr, sig, GspFwWprMeta, sysmemAddrOfSignature); F(gsp_wpr, sig_size, GspFwWprMeta, sizeOfSignature); F(gsp_wpr, small_heap, GspFwWprMeta, nonWprHeapSize);
F(gsp_wpr, heap, GspFwWprMeta, gspFwHeapSize); F(gsp_wpr, frts_size, GspFwWprMeta, frtsSize); F(gsp_wpr, fb_size, GspFwWprMeta, fbSize); F(gsp_wpr, vga_size, GspFwWprMeta, vgaWorkspaceSize);
F(gsp_wpr, partitions, GspFwWprMeta, gspFwHeapVfPartitionCount); F(gsp_wpr, flags, GspFwWprMeta, flags); F(gsp_wpr, pmu_size, GspFwWprMeta, pmuReservedSize);
V(GSP_WPR_MAGIC, GSP_FW_WPR_META_MAGIC); V(1, GSP_FW_WPR_META_REVISION);
V(22 << 20, GSP_FW_HEAP_PARAM_OS_SIZE_LIBOS3_BAREMETAL); V(14 << 20, GSP_FW_HEAP_PARAM_BASE_RM_SIZE_GH100); V(96 << 10, GSP_FW_HEAP_PARAM_SIZE_PER_GB_FB); V(96 << 20, GSP_FW_HEAP_PARAM_CLIENT_ALLOC_SIZE);

SIZE(gsp_fmc_args, GSP_FMC_BOOT_PARAMS);
F(gsp_fmc_args, wpr.target, GSP_FMC_BOOT_PARAMS, bootGspRmParams.target); F(gsp_fmc_args, wpr.size, GSP_FMC_BOOT_PARAMS, bootGspRmParams.gspRmDescSize);
F(gsp_fmc_args, wpr.at, GSP_FMC_BOOT_PARAMS, bootGspRmParams.gspRmDescOffset); F(gsp_fmc_args, wpr.is_rm, GSP_FMC_BOOT_PARAMS, bootGspRmParams.bIsGspRmBoot);
F(gsp_fmc_args, libos.target, GSP_FMC_BOOT_PARAMS, gspRmParams.target); F(gsp_fmc_args, libos.at, GSP_FMC_BOOT_PARAMS, gspRmParams.bootArgsOffset);
V(GSP_COHERENT, GSP_DMA_TARGET_COHERENT_SYSTEM);

SIZE(gsp_cot, NVDM_PAYLOAD_COT);
F(gsp_cot, version, NVDM_PAYLOAD_COT, version); F(gsp_cot, size, NVDM_PAYLOAD_COT, size); F(gsp_cot, fmc, NVDM_PAYLOAD_COT, gspFmcSysmemOffset);
F(gsp_cot, frts_sys, NVDM_PAYLOAD_COT, frtsSysmemOffset); F(gsp_cot, frts, NVDM_PAYLOAD_COT, frtsVidmemOffset); F(gsp_cot, frts_size, NVDM_PAYLOAD_COT, frtsVidmemSize);
F(gsp_cot, hash, NVDM_PAYLOAD_COT, hash384); F(gsp_cot, key, NVDM_PAYLOAD_COT, publicKey); F(gsp_cot, sig, NVDM_PAYLOAD_COT, signature); F(gsp_cot, args, NVDM_PAYLOAD_COT, gspBootArgsSysmemOffset);
V(NVDM_COT, NVDM_TYPE_COT); V(NVDM_RESPONSE, NVDM_TYPE_FSP_RESPONSE);

SIZE(gsp_region, LibosMemoryRegionInitArgument);
F(gsp_region, id, LibosMemoryRegionInitArgument, id8); F(gsp_region, at, LibosMemoryRegionInitArgument, pa); F(gsp_region, size, LibosMemoryRegionInitArgument, size);
F(gsp_region, kind, LibosMemoryRegionInitArgument, kind); F(gsp_region, loc, LibosMemoryRegionInitArgument, loc);
V(1, LIBOS_MEMORY_REGION_CONTIGUOUS); V(1, LIBOS_MEMORY_REGION_LOC_SYSMEM);
SIZE(gsp_rm_args, GSP_ARGUMENTS_CACHED);
F(gsp_rm_args, pages, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.sharedMemPhysAddr); F(gsp_rm_args, npages, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.pageTableEntryCount);
F(gsp_rm_args, cmd_at, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.cmdQueueOffset); F(gsp_rm_args, stat_at, GSP_ARGUMENTS_CACHED, messageQueueInitArguments.statQueueOffset);
F(gsp_rm_args, instance, GSP_ARGUMENTS_CACHED, gpuInstance); F(gsp_rm_args, dmem_stack, GSP_ARGUMENTS_CACHED, bDmemStack);
SIZE(gsp_ucode, RM_RISCV_UCODE_DESC);
F(gsp_ucode, app, RM_RISCV_UCODE_DESC, appVersion); F(gsp_ucode, manifest, RM_RISCV_UCODE_DESC, manifestOffset); F(gsp_ucode, data, RM_RISCV_UCODE_DESC, monitorDataOffset); F(gsp_ucode, code, RM_RISCV_UCODE_DESC, monitorCodeOffset);

SIZE(gsp_queue, msgqTxHeader);
F(gsp_queue, version, msgqTxHeader, version); F(gsp_queue, size, msgqTxHeader, size); F(gsp_queue, msg_size, msgqTxHeader, msgSize); F(gsp_queue, msg_count, msgqTxHeader, msgCount);
F(gsp_queue, write, msgqTxHeader, writePtr); F(gsp_queue, flags, msgqTxHeader, flags); F(gsp_queue, rx_at, msgqTxHeader, rxHdrOff); F(gsp_queue, entry_at, msgqTxHeader, entryOff);
V(sizeof(struct gsp_elem), __builtin_offsetof(GSP_MSG_QUEUE_ELEMENT, rpc));
F(gsp_elem, sum, GSP_MSG_QUEUE_ELEMENT, checkSum); F(gsp_elem, seq, GSP_MSG_QUEUE_ELEMENT, seqNum); F(gsp_elem, count, GSP_MSG_QUEUE_ELEMENT, elemCount);
SIZE(gsp_rpc, rpc_message_header_v);
F(gsp_rpc, version, rpc_message_header_v, header_version); F(gsp_rpc, sig, rpc_message_header_v, signature); F(gsp_rpc, length, rpc_message_header_v, length); F(gsp_rpc, fn, rpc_message_header_v, function);
F(gsp_rpc, result, rpc_message_header_v, rpc_result); F(gsp_rpc, result2, rpc_message_header_v, rpc_result_private); F(gsp_rpc, seq, rpc_message_header_v, sequence);
V(GSP_RPC_SIG, NV_VGPU_MSG_SIGNATURE_VALID); V(GSP_RPC_PENDING, NV_VGPU_MSG_RESULT_RPC_PENDING);
V(RPC_FREE, NV_VGPU_MSG_FUNCTION_FREE); V(RPC_UNLOADING, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER); V(RPC_STATIC_INFO, NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO);
V(RPC_CONTINUED, NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD); V(RPC_SYSTEM_INFO, NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO); V(RPC_REGISTRY, NV_VGPU_MSG_FUNCTION_SET_REGISTRY);
V(RPC_CONTROL, NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL); V(RPC_ALLOC, NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC);
V(EV_INIT_DONE, NV_VGPU_MSG_EVENT_GSP_INIT_DONE); V(EV_CPU_SEQUENCER, NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER); V(EV_MMU_FAULT, NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED); V(EV_ERROR_LOG, NV_VGPU_MSG_EVENT_OS_ERROR_LOG);

V(SYSTEM_SIZE, sizeof(GspSystemInfo)); /* (from the table in gsp.c) */
F(gsp_system, regs, GspSystemInfo, gpuPhysAddr); F(gsp_system, fb, GspSystemInfo, gpuPhysFbAddr); F(gsp_system, inst, GspSystemInfo, gpuPhysInstAddr); F(gsp_system, where, GspSystemInfo, nvDomainBusDeviceFunc);
F(gsp_system, max_user_va, GspSystemInfo, maxUserVa); F(gsp_system, mirror, GspSystemInfo, pciConfigMirrorBase); F(gsp_system, mirror_size, GspSystemInfo, pciConfigMirrorSize);
F(gsp_system, id, GspSystemInfo, PCIDeviceID); F(gsp_system, sub_id, GspSystemInfo, PCISubDeviceID); F(gsp_system, revision, GspSystemInfo, PCIRevisionID);
F(gsp_system, hypervisor, GspSystemInfo, hypervisorType); F(gsp_system, passthrough, GspSystemInfo, bIsPassthru); F(gsp_system, page_size, GspSystemInfo, hostPageSize);
SIZE(gsp_reg_table, PACKED_REGISTRY_TABLE); SIZE(gsp_reg_entry, PACKED_REGISTRY_ENTRY);
F(gsp_reg_table, n, PACKED_REGISTRY_TABLE, numEntries); F(gsp_reg_entry, name_at, PACKED_REGISTRY_ENTRY, nameOffset); F(gsp_reg_entry, type, PACKED_REGISTRY_ENTRY, type);
F(gsp_reg_entry, data, PACKED_REGISTRY_ENTRY, data); F(gsp_reg_entry, length, PACKED_REGISTRY_ENTRY, length); V(1, REGISTRY_TABLE_ENTRY_TYPE_DWORD);

SIZE(gsp_alloc, rpc_gsp_rm_alloc_v); SIZE(gsp_control, rpc_gsp_rm_control_v); SIZE(gsp_unload, rpc_unloading_guest_driver_v); SIZE(gsp_free, rpc_free_v);
F(gsp_alloc, client, rpc_gsp_rm_alloc_v, hClient); F(gsp_alloc, parent, rpc_gsp_rm_alloc_v, hParent); F(gsp_alloc, object, rpc_gsp_rm_alloc_v, hObject); F(gsp_alloc, cls, rpc_gsp_rm_alloc_v, hClass);
F(gsp_alloc, status, rpc_gsp_rm_alloc_v, status); F(gsp_alloc, size, rpc_gsp_rm_alloc_v, paramsSize); F(gsp_alloc, flags, rpc_gsp_rm_alloc_v, flags);
F(gsp_control, client, rpc_gsp_rm_control_v, hClient); F(gsp_control, object, rpc_gsp_rm_control_v, hObject); F(gsp_control, cmd, rpc_gsp_rm_control_v, cmd); F(gsp_control, status, rpc_gsp_rm_control_v, status);
F(gsp_control, size, rpc_gsp_rm_control_v, paramsSize); F(gsp_control, flags, rpc_gsp_rm_control_v, flags); F(gsp_unload, level, rpc_unloading_guest_driver_v, newLevel);
F(gsp_free, client, rpc_free_v, params.hRoot); F(gsp_free, parent, rpc_free_v, params.hObjectParent); F(gsp_free, object, rpc_free_v, params.hObjectOld); F(gsp_free, status, rpc_free_v, params.status);

SIZE(gsp_set_dir, rpc_set_page_directory_v); SIZE(gsp_unset_dir, NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS); SIZE(gsp_levels, NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS);
F(gsp_set_dir, client, rpc_set_page_directory_v, hClient); F(gsp_set_dir, device, rpc_set_page_directory_v, hDevice); F(gsp_set_dir, pasid, rpc_set_page_directory_v, pasid);
F(gsp_set_dir, at, rpc_set_page_directory_v, params.physAddress); F(gsp_set_dir, entries, rpc_set_page_directory_v, params.numEntries); F(gsp_set_dir, flags, rpc_set_page_directory_v, params.flags);
F(gsp_set_dir, vaspace, rpc_set_page_directory_v, params.hVASpace); F(gsp_set_dir, channel, rpc_set_page_directory_v, params.chId); F(gsp_set_dir, subdevice, rpc_set_page_directory_v, params.subDeviceId); F(gsp_set_dir, pasid2, rpc_set_page_directory_v, params.pasid);
F(gsp_unset_dir, vaspace, NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS, hVASpace); F(gsp_unset_dir, subdevice, NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS, subDeviceId);
#define L NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS
F(gsp_levels, subdevice, L, hSubDevice); F(gsp_levels, subdevice_id, L, subDeviceId); F(gsp_levels, page, L, pageSize); F(gsp_levels, first, L, virtAddrLo); F(gsp_levels, last, L, virtAddrHi); F(gsp_levels, n, L, numLevelsToCopy); F(gsp_levels, level, L, levels);
F(gsp_levels, level[1].at, L, levels[1].physAddress); F(gsp_levels, level[1].size, L, levels[1].size); F(gsp_levels, level[1].aperture, L, levels[1].aperture); F(gsp_levels, level[1].shift, L, levels[1].pageShift);
V(RPC_SET_PAGE_DIRECTORY, NV_VGPU_MSG_FUNCTION_SET_PAGE_DIRECTORY); V(GSP_UNSET_PAGE_DIRECTORY, NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY); V(GSP_COPY_SERVER_RESERVED_PDES, NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES);
V(1 << 3, DRF_DEF(0080, _CTRL_DMA_SET_PAGE_DIRECTORY_FLAGS, _ALL_CHANNELS, _TRUE) | DRF_DEF(0080, _CTRL_DMA_SET_PAGE_DIRECTORY_FLAGS, _APERTURE, _VIDMEM)); V(1, GMMU_APERTURE_VIDEO);
V(GSP_VA_ITS, SPLIT_VAS_SERVER_RM_MANAGED_VA_START); V(GSP_VA_ITS_SIZE, SPLIT_VAS_SERVER_RM_MANAGED_VA_SIZE);
V(1 << 3 | 1 << 6, NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED | NV_VASPACE_ALLOCATION_FLAGS_ENABLE_PAGE_FAULTING);
#define PTE(f, v) DRF_DEF64(_MMU_VER3, _PTE, f, v)
#define PDE(f, v) DRF_DEF64(_MMU_VER3, _PDE, f, v)
V(GSP_PTE_VRAM, PTE(_VALID, _TRUE) | PTE(_APERTURE, _VIDEO_MEMORY) | PTE(_PCF, _REGULAR_RW_ATOMIC_CACHED_ACE) | DRF_NUM64(_MMU_VER3, _PTE, _KIND, 6));
V(GSP_PTE_HOST, PTE(_VALID, _TRUE) | PTE(_APERTURE, _SYSTEM_COHERENT_MEMORY) | PTE(_PCF, _REGULAR_RW_ATOMIC_UNCACHED_ACE) | DRF_NUM64(_MMU_VER3, _PTE, _KIND, 6));
V(GSP_PDE_VRAM, PDE(_IS_PTE, _FALSE) | PDE(_APERTURE, _VIDEO_MEMORY) | PDE(_PCF, _VALID_CACHED_ATS_NOT_ALLOWED));
V(GSP_ENTRY_AT, DRF_SHIFTMASK64(NV_MMU_VER3_PTE_ADDRESS)); V(GSP_ENTRY_AT, DRF_SHIFTMASK64(NV_MMU_VER3_PDE_ADDRESS));
/* (the two halves of level 4: the first for 64 KB pages, whose table can be at a multiple of 256; the second as an entry of its own) */
V(1ull << 1 | 2ull << 3, DRF_DEF64(_MMU_VER3, _DUAL_PDE, _APERTURE_BIG, _VIDEO_MEMORY) | DRF_DEF64(_MMU_VER3, _DUAL_PDE, _PCF_BIG, _VALID_CACHED_ATS_NOT_ALLOWED)); V(8, DRF_BASE(NV_MMU_VER3_DUAL_PDE_ADDRESS_BIG)); V(16, NV_MMU_VER3_DUAL_PDE__SIZE);
V(64 + 1, DRF_BASE(NV_MMU_VER3_DUAL_PDE_APERTURE_SMALL)); V(64 + 3, DRF_BASE(NV_MMU_VER3_DUAL_PDE_PCF_SMALL)); V(64 + 12, DRF_BASE(NV_MMU_VER3_DUAL_PDE_ADDRESS_SMALL));
#define INV(f, v) DRF_DEF(_VIRTUAL_FUNCTION_PRIV, _MMU_INVALIDATE, f, v)
V(GSP_MMU_INVALIDATE, DRF_BASE(NV_VIRTUAL_FUNCTION_FULL_PHYS_OFFSET) + NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE);
V(GSP_INVALIDATE_ALL, INV(_ALL_VA, _TRUE) | INV(_ALL_PDB, _TRUE) | INV(_SYS_MEMBAR, _TRUE) | INV(_ACK, _GLOBALLY) | INV(_TRIGGER, _TRUE));
V(GSP_INVALIDATE_BUSY, INV(_TRIGGER, _TRUE));

SIZE(gsp_static, GspStaticConfigInfo); SIZE(gsp_fb_region, NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO);
F(gsp_static, nregions, GspStaticConfigInfo, fbRegionInfoParams.numFBRegions); F(gsp_static, region, GspStaticConfigInfo, fbRegionInfoParams.fbRegion); F(gsp_static, fb_length, GspStaticConfigInfo, fb_length);
F(gsp_static, bus_width, GspStaticConfigInfo, fb_bus_width); F(gsp_static, ram_type, GspStaticConfigInfo, fb_ram_type); F(gsp_static, l2_size, GspStaticConfigInfo, l2_cache_size); F(gsp_static, name, GspStaticConfigInfo, gpuNameString);
F(gsp_static, gid, GspStaticConfigInfo, gidInfo.data); F(gsp_static, client, GspStaticConfigInfo, hInternalClient); F(gsp_static, device, GspStaticConfigInfo, hInternalDevice); F(gsp_static, subdevice, GspStaticConfigInfo, hInternalSubdevice);
F(gsp_fb_region, base, NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO, base); F(gsp_fb_region, limit, NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO, limit); F(gsp_fb_region, reserved, NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO, reserved);
F(gsp_fb_region, protected_, NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO, bProtected);

/* ---- channels ---- */
#define T rpc_rc_triggered_v
SIZE(gsp_rc, T); F(gsp_rc, engine, T, nv2080EngineType); F(gsp_rc, channel, T, chid); F(gsp_rc, type, T, exceptType); F(gsp_rc, scope, T, scope);
F(gsp_rc, at_lo, T, mmuFaultAddrLo); F(gsp_rc, at_hi, T, mmuFaultAddrHi); F(gsp_rc, fault, T, mmuFaultType); V(EV_RC_TRIGGERED, NV_VGPU_MSG_EVENT_RC_TRIGGERED);
#undef T
V(GSP_ROOT, NV01_ROOT); V(GSP_DEVICE, NV01_DEVICE_0); V(GSP_SUBDEVICE, NV20_SUBDEVICE_0); V(GSP_VASPACE, FERMI_VASPACE_A); V(GSP_GROUP, KEPLER_CHANNEL_GROUP_A); V(GSP_CTXSHARE, FERMI_CONTEXT_SHARE_A);
V(GSP_GPFIFO_B, BLACKWELL_CHANNEL_GPFIFO_B); V(GSP_COMPUTE_B, BLACKWELL_COMPUTE_B); V(GSP_COPY_B, BLACKWELL_DMA_COPY_B);
SIZE(gsp_root, NV0000_ALLOC_PARAMETERS); F(gsp_root, client, NV0000_ALLOC_PARAMETERS, hClient); F(gsp_root, pid, NV0000_ALLOC_PARAMETERS, processID); F(gsp_root, name, NV0000_ALLOC_PARAMETERS, processName);
SIZE(gsp_device, NV0080_ALLOC_PARAMETERS); F(gsp_device, share, NV0080_ALLOC_PARAMETERS, hClientShare); F(gsp_device, mode, NV0080_ALLOC_PARAMETERS, vaMode); V(4, sizeof(NV2080_ALLOC_PARAMETERS));
SIZE(gsp_vaspace, NV_VASPACE_ALLOCATION_PARAMETERS); F(gsp_vaspace, flags, NV_VASPACE_ALLOCATION_PARAMETERS, flags); F(gsp_vaspace, base, NV_VASPACE_ALLOCATION_PARAMETERS, vaBase); V(GSP_VASPACE_EXTERNAL, NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED);
SIZE(gsp_group, NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS); F(gsp_group, vaspace, NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS, hVASpace); F(gsp_group, engine, NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS, engineType);
SIZE(gsp_ctxshare, NV_CTXSHARE_ALLOCATION_PARAMETERS); F(gsp_ctxshare, vaspace, NV_CTXSHARE_ALLOCATION_PARAMETERS, hVASpace); F(gsp_ctxshare, flags, NV_CTXSHARE_ALLOCATION_PARAMETERS, flags); V(1, NV_CTXSHARE_ALLOCATION_FLAGS_SUBCONTEXT_ASYNC);
SIZE(gsp_desc, NV_MEMORY_DESC_PARAMS); F(gsp_desc, at, NV_MEMORY_DESC_PARAMS, base); F(gsp_desc, size, NV_MEMORY_DESC_PARAMS, size); F(gsp_desc, space, NV_MEMORY_DESC_PARAMS, addressSpace); F(gsp_desc, cache, NV_MEMORY_DESC_PARAMS, cacheAttrib);
V(GSP_IN_VRAM, ADDR_FBMEM); V(GSP_UNCACHED, NV_MEMORY_UNCACHED);
#define T NV_CHANNEL_ALLOC_PARAMS
SIZE(gsp_channel, T); F(gsp_channel, ring, T, gpFifoOffset); F(gsp_channel, entries, T, gpFifoEntries); F(gsp_channel, flags, T, flags); F(gsp_channel, ctxshare, T, hContextShare); F(gsp_channel, vaspace, T, hVASpace);
F(gsp_channel, userd_memory, T, hUserdMemory); F(gsp_channel, userd_offset, T, userdOffset); F(gsp_channel, engine, T, engineType); F(gsp_channel, instance, T, instanceMem); F(gsp_channel, userd, T, userdMem);
F(gsp_channel, ramfc, T, ramfcMem); F(gsp_channel, methods, T, mthdbufMem); F(gsp_channel, internal, T, internalFlags); F(gsp_channel, error_at, T, errorNotifierMem); F(gsp_channel, pid, T, ProcessID);
#undef T
V(GSP_CHANNEL_PRIVILEGED, DRF_DEF(OS04, _FLAGS, _PRIVILEGED_CHANNEL, _TRUE));
V(GSP_CHANNEL_ID(0x7a5), DRF_DEF(OS04, _FLAGS, _CHANNEL_USERD_INDEX_PAGE_FIXED, _TRUE) | DRF_NUM(OS04, _FLAGS, _CHANNEL_USERD_INDEX_VALUE, 0x7a5 % 8) | DRF_NUM(OS04, _FLAGS, _CHANNEL_USERD_INDEX_PAGE_VALUE, 0x7a5 / 8));
V(GSP_INTERNAL_KERNEL, DRF_DEF(_KERNELCHANNEL, _ALLOC_INTERNALFLAGS, _PRIVILEGE, _KERNEL));
V(GSP_INTERNAL_NO_NOTIFIERS, DRF_DEF(_KERNELCHANNEL, _ALLOC_INTERNALFLAGS, _ERROR_NOTIFIER_TYPE, _NONE) | DRF_DEF(_KERNELCHANNEL, _ALLOC_INTERNALFLAGS, _ECC_ERROR_NOTIFIER_TYPE, _NONE));
V(GSP_ENGINE_GRAPHICS, NV2080_ENGINE_TYPE_GRAPHICS);
SIZE(gsp_engine, NV2080_CTRL_FIFO_DEVICE_ENTRY); F(gsp_engine, name, NV2080_CTRL_FIFO_DEVICE_ENTRY, engineName); V(2, ENGINE_INFO_TYPE_RM_ENGINE_TYPE); V(3, ENGINE_INFO_TYPE_RUNLIST);
#define T NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS
SIZE(gsp_engines, T); F(gsp_engines, base, T, baseIndex); F(gsp_engines, n, T, numEntries); F(gsp_engines, more, T, bMore); F(gsp_engines, e, T, entries); V(GSP_GET_ENGINES, NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE);
#undef T
SIZE(gsp_gr_info, NV2080_CTRL_INTERNAL_STATIC_GR_GET_INFO_PARAMS); F(gsp_gr_info, v[1], NV2080_CTRL_INTERNAL_STATIC_GR_GET_INFO_PARAMS, engineInfo[1]); V(GSP_GET_GR_INFO, NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_INFO);
V(GR_SM_VERSION, NV2080_CTRL_GR_INFO_INDEX_SM_VERSION); V(GR_WARPS_PER_SM, NV2080_CTRL_GR_INFO_INDEX_MAX_WARPS_PER_SM); V(GR_GPCS, NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_GPCS); V(GR_TPC_PER_GPC, NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_TPC_PER_GPC);
V(GR_SM_PER_TPC, NV2080_CTRL_GR_INFO_INDEX_LITTER_NUM_SM_PER_TPC); V(GR_SUBCONTEXTS, NV2080_CTRL_GR_INFO_INDEX_MAX_SUBCONTEXT_COUNT);
SIZE(gsp_ctx_info, NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS); F(gsp_ctx_info, v[1], NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS, engineContextBuffersInfo[1]);
V(GSP_GET_CTX_INFO, NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO); V(GSP_GET_METHODS_SIZE, NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE); V(4, sizeof(NV2080_CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE_PARAMS));
#define T NV2080_CTRL_GPU_PROMOTE_CTX_PARAMS
SIZE(gsp_promote, T); F(gsp_promote, engine, T, engineType); F(gsp_promote, of, T, hChanClient); F(gsp_promote, object, T, hObject); F(gsp_promote, n, T, entryCount); F(gsp_promote, e, T, promoteEntry); V(GSP_PROMOTE_CTX, NV2080_CTRL_CMD_GPU_PROMOTE_CTX);
#undef T
#define T NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ENTRY
SIZE(gsp_promoted, T); F(gsp_promoted, at, T, gpuPhysAddr); F(gsp_promoted, va, T, gpuVirtAddr); F(gsp_promoted, size, T, size); F(gsp_promoted, attr, T, physAttr); F(gsp_promoted, id, T, bufferId);
F(gsp_promoted, initialize, T, bInitialize); F(gsp_promoted, unmapped, T, bNonmapped);
#undef T
V(GSP_PROMOTE_VRAM, DRF_DEF(2080, _CTRL_GPU_INITIALIZE_CTX, _APERTURE, _VIDMEM) | DRF_DEF(2080, _CTRL_GPU_INITIALIZE_CTX, _GPU_CACHEABLE, _NO));
/* a buffer's number for the firmware, and its place in the list of sizes: gsp_chan.c's table */
#define ID(a, b, at, k) V(a, NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ID_##b); V(at, NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_ENGINE_ID_GRAPHICS##k)
ID(CTX_MAIN, MAIN, 0, ); ID(CTX_PATCH, PATCH, 16, _PATCH); ID(CTX_BUNDLE, BUFFER_BUNDLE_CB, 17, _BUNDLE_CB); ID(CTX_POOL, PAGEPOOL, 18, _PAGEPOOL_GLOBAL); ID(CTX_ATTRIBUTE, ATTRIBUTE_CB, 19, _ATTRIBUTE_CB);
ID(CTX_RTV, RTV_CB_GLOBAL, 20, _RTV_CB_GLOBAL); ID(CTX_FECS, FECS_EVENT, 23, _FECS_EVENT); ID(CTX_ACCESS, PRIV_ACCESS_MAP, 24, _PRIV_ACCESS_MAP); V(CTX_ALL_ACCESS, NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ID_UNRESTRICTED_PRIV_ACCESS_MAP);
V(GSP_GET_TOKEN, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN); V(4, sizeof(NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS)); V(GSP_SCHEDULE, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE);
V(__builtin_offsetof(NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS, bEnable), 0); V(2, sizeof(NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS));
V(GSP_DOORBELL, DRF_BASE(NV_VIRTUAL_FUNCTION_FULL_PHYS_OFFSET) + NV_VIRTUAL_FUNCTION_DOORBELL); V(GSP_DOORBELL_RUNLIST, DRF_DEF(_VIRTUAL_FUNCTION, _DOORBELL, _RUNLIST_DOORBELL, _ENABLE)); V(1 << 16, DRF_NUM(_VIRTUAL_FUNCTION, _DOORBELL, _RUNLIST_ID, 1));
V(GSP_USERD, sizeof(Nvca6fControl)); V(USERD_PUT, __builtin_offsetof(Nvca6fControl, GPPut));
V(GSP_ENTRY(0, 3) >> 32, DRF_DEF(CA6F, _GP_ENTRY1, _LEVEL, _SUBROUTINE) | DRF_NUM(CA6F, _GP_ENTRY1, _LENGTH, 3));
#define T NV2080_CTRL_INTERNAL_STATIC_GR_GET_GLOBAL_SM_ORDER_PARAMS
SIZE(gsp_sm_order, T); F(gsp_sm_order, v[1], T, globalSmOrder[1]); F(gsp_sm_order, v[1].sms, T, globalSmOrder[1].numSm); V(GSP_GET_SM_ORDER, NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_GLOBAL_SM_ORDER);
#undef T
V(GSP_SCHEDULE_ONE, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE); V(2, sizeof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS)); V(GSP_BIND, NVA06F_CTRL_CMD_BIND); V(4, sizeof(NVA06F_CTRL_BIND_PARAMS));
V(GSP_GET_PSTATE, NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE); V(4, sizeof(NV2080_CTRL_PERF_GET_CURRENT_PSTATE_PARAMS));
V(GSP_ENGINE_COPY0, NV2080_ENGINE_TYPE_COPY0); V(GSP_ENGINE_COPY0 + 9, NV2080_ENGINE_TYPE_COPY9); V(GSP_ENGINE_COPY0, RM_ENGINE_TYPE_COPY0); V(GSP_ENGINE_COPY0 + 9, RM_ENGINE_TYPE_COPY9);
