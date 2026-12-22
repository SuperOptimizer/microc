/* gsp_abi.h - what a program and the card's firmware exchange in memory, for the firmware of NVIDIA's driver 570: the
   structures of its open-gpu-kernel-modules (MIT), by their names there, with the fields that nvrm uses named and the
   others as padding. tests/gsp_layout.sh compares them with NVIDIA's own headers. */
#ifndef GSP_ABI_H
#define GSP_ABI_H

typedef unsigned char gsp_u8;
typedef unsigned short gsp_u16;
typedef unsigned int gsp_u32;
typedef unsigned long long gsp_u64;

/* GspFwWprMeta: the firmware image's parts, and how much of the end of the card's memory it takes */
struct gsp_wpr {
    gsp_u64 magic, revision;
    gsp_u64 image, image_size;          /* sysmemAddrOfRadix3Elf: a list of a list of a list of its pages */
    gsp_u64 boot, boot_size;            /* the bootloader, in one piece */
    gsp_u64 boot_code, boot_data, boot_manifest; /* where in it */
    gsp_u64 sig, sig_size;
    gsp_u64 rsvd_start, small_heap_at, small_heap; /* nonWprHeapSize */
    gsp_u64 wpr_start, heap_at, heap;   /* gspFwHeapSize */
    gsp_u64 fw_at, boot_at, frts_at, frts_size, wpr_end, fb_size;
    gsp_u64 vga_at, vga_size;
    gsp_u64 rest[5];                    /* (bootCount, the partitions, the crash queue) */
    gsp_u8 partitions, flags, pad[2];
    gsp_u32 pmu_size;
    gsp_u64 verified;
};
#define GSP_WPR_MAGIC 0xdc3aae21371a60b3ull

/* GSP_FMC_BOOT_PARAMS: what the first program on the GSP (the "FMC", which the FSP starts) is told */
struct gsp_fmc_args {
    gsp_u32 regkeys, pad0;
    struct { gsp_u32 target, size; gsp_u64 at, carveout; gsp_u32 carveout_size; gsp_u8 is_rm, pad[3]; } wpr; /* bootGspRmParams */
    struct { gsp_u32 target, pad; gsp_u64 at; } libos;                                                        /* gspRmParams */
    gsp_u64 spdm[3];
};
enum { GSP_COHERENT = 1 };              /* GSP_DMA_TARGET_COHERENT_SYSTEM */

/* NVDM_PAYLOAD_COT, "chain of trust": the message that has the FSP check and start the FMC. It is packed, and so the
   addresses are halves here. */
struct gsp_cot {
    gsp_u16 version, size;
    gsp_u32 fmc[2], frts_sys[2], frts_sys_size, frts[2], frts_size;
    gsp_u8 hash[48], key[384], sig[384];
    gsp_u32 args[2];
};
enum { NVDM_COT = 0x14, NVDM_RESPONSE = 0x15 };

/* LibosMemoryRegionInitArgument: memory by its name, for the GSP's operating system */
struct gsp_region {
    gsp_u64 id, at, size;
    gsp_u8 kind, loc, pad[6];
};
/* GSP_ARGUMENTS_CACHED: the region RMARGS */
struct gsp_rm_args {
    gsp_u64 pages; gsp_u32 npages, pad0; gsp_u64 cmd_at, stat_at; /* MESSAGE_QUEUE_INIT_ARGUMENTS */
    gsp_u32 resume[3], instance;
    gsp_u8 dmem_stack, pad1[7];
    gsp_u64 profiler[2];
};
/* RM_RISCV_UCODE_DESC, at the bootloader file's start behind its nvfw_bin_hdr */
struct gsp_bin { gsp_u32 magic, version, size, desc_at, data_at, data_size; };
struct gsp_ucode { gsp_u32 version, w1[6], app, manifest, manifest_size, data, data_size, code, code_size, w2[7]; };

/* the queues: msgqTxHeader, GSP_MSG_QUEUE_ELEMENT without its rpc, and that: rpc_message_header_v */
struct gsp_queue { gsp_u32 version, size, msg_size, msg_count, write, flags, rx_at, entry_at; };
struct gsp_elem { gsp_u8 auth[32]; gsp_u32 sum, seq, count, pad; };
struct gsp_rpc { gsp_u32 version, sig, length, fn, result, result2, seq, spare; };
#define GSP_RPC_SIG 0x43505256u         /* "VRPC" */
#define GSP_RPC_PENDING 0xffffffffu

enum { /* NV_VGPU_MSG_FUNCTION_* */
    RPC_FREE = 10, RPC_UNLOADING = 47, RPC_SET_PAGE_DIRECTORY = 54, RPC_STATIC_INFO = 65, RPC_CONTINUED = 71, RPC_SYSTEM_INFO = 72, RPC_REGISTRY = 73,
    RPC_CONTROL = 76, RPC_ALLOC = 103,
    /* NV_VGPU_MSG_EVENT_* */
    EV_INIT_DONE = 0x1001, EV_CPU_SEQUENCER = 0x1002, EV_RC_TRIGGERED = 0x1004, EV_MMU_FAULT = 0x1005, EV_ERROR_LOG = 0x1006
};

/* GspSystemInfo: 928 bytes for 570.144, 936 for 570.190 */
struct gsp_system {
    gsp_u64 regs, fb, inst, io, where;  /* where the BARs are, and the card: domain << 32 | bus << 8 | device */
    gsp_u64 w1[4], max_user_va;
    gsp_u32 mirror, mirror_size, id, sub_id, revision;
    gsp_u8 pad1[736];
    gsp_u32 hypervisor;
    gsp_u8 passthrough, pad2[79];
    gsp_u64 page_size;
    gsp_u8 pad3[8];
};
/* PACKED_REGISTRY_TABLE, PACKED_REGISTRY_ENTRY: settings by name */
struct gsp_reg_table { gsp_u32 size, n; };
struct gsp_reg_entry { gsp_u32 name_at; gsp_u8 type, pad[3]; gsp_u32 data, length; };

/* rpc_gsp_rm_alloc_v, rpc_gsp_rm_control_v; the object's own parameters follow. rpc_free_v. rpc_unloading_guest_driver_v */
struct gsp_alloc { gsp_u32 client, parent, object, cls, status, size, flags, pad; };
struct gsp_control { gsp_u32 client, object, cmd, status, size, flags; };
struct gsp_free { gsp_u32 client, parent, object, status; };
struct gsp_unload { gsp_u8 suspending, gc6, pad[2]; gsp_u32 level; };

/* rpc_set_page_directory_v with its NV0080_CTRL_DMA_SET_PAGE_DIRECTORY_PARAMS_v1E_05: the address space is somebody else's,
   and there are its page tables. NV0080_CTRL_DMA_UNSET_PAGE_DIRECTORY_PARAMS */
struct gsp_set_dir { gsp_u32 client, device, pasid, pad; gsp_u64 at; gsp_u32 entries, flags, vaspace, channel, subdevice, pasid2; };
struct gsp_unset_dir { gsp_u32 vaspace, subdevice; };
#define GSP_UNSET_PAGE_DIRECTORY 0x801814u
/* NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS */
struct gsp_level { gsp_u64 at, size; gsp_u32 aperture; gsp_u8 shift, pad[3]; };
struct gsp_levels { gsp_u32 subdevice, subdevice_id; gsp_u64 page, first, last; gsp_u32 n, pad; struct gsp_level level[6]; };
#define GSP_COPY_SERVER_RESERVED_PDES 0x90f10106u

/* The page tables' entries (dev_mmu.h: NV_MMU_VER3_*). All of them have where in bits 51:12. An entry for a page: valid,
   where it is (0 the card's memory, 2 the computer's), "PCF" (0 cached, 1 not: read, written, atomics), a kind; for a
   table: where that is (1, 2), "PCF" 2. */
#define GSP_PTE_VRAM 0x601ull
#define GSP_PTE_HOST 0x60dull
#define GSP_PDE_VRAM 0x12ull
#define GSP_ENTRY_AT 0x000ffffffffff000ull
#define GSP_ENTRY_VALID 1ull
/* NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE: all addresses of all spaces, seen by everybody, and what was written before it
   has arrived; the top bit starts it, and is 0 when it is done */
#define GSP_MMU_INVALIDATE 0xb830b0u
#define GSP_INVALIDATE_ALL 0x800000c3u
#define GSP_INVALIDATE_BUSY 0x80000000u

/* GspStaticConfigInfo: what the GSP found out about the card */
struct gsp_fb_region { gsp_u64 base, limit, reserved; gsp_u32 performance; gsp_u8 compressed, iso, protected_, black[17]; };
struct gsp_static {
    gsp_u8 pad0[36], gid[256], pad5[52]; /* gid: its UUID, 16 bytes */
    gsp_u32 nregions, pad1;
    struct gsp_fb_region region[16];    /* which parts of its memory there are for others */
    gsp_u8 pad2[104];
    gsp_u64 fb_length, fbio_mask;
    gsp_u32 bus_width, ram_type;
    gsp_u64 fbp_mask;
    gsp_u32 l2_size;
    char name[64];
    gsp_u8 pad3[276];
    gsp_u32 client, device, subdevice;  /* the GSP's own objects */
    gsp_u8 pad4[44];
};

/* rpc_rc_triggered_v: a channel was stopped (and those of its group with it) */
struct gsp_rc { gsp_u32 engine, channel, gfid, level, type, scope, partition, at_lo, at_hi, fault; gsp_u8 callback, pad[3]; gsp_u32 journal; };

/* ---- channels ---- */
enum { /* classes: NV01_ROOT, NV01_DEVICE_0 ...; those with a letter in the name are the GB20x's */
    GSP_ROOT = 0, GSP_DEVICE = 0x80, GSP_SUBDEVICE = 0x2080, GSP_VASPACE = 0x90f1, GSP_GROUP = 0xa06c, GSP_CTXSHARE = 0x9067,
    GSP_GPFIFO_B = 0xca6f, GSP_COMPUTE_B = 0xcec0, GSP_COPY_B = 0xcab5
};
/* NV0000_ALLOC_PARAMETERS, NV0080_, NV2080_; NV_VASPACE_ALLOCATION_PARAMETERS, NV_CHANNEL_GROUP_, NV_CTXSHARE_ */
struct gsp_root { gsp_u32 client, pid; char name[100]; gsp_u32 pad; gsp_u64 info; };
struct gsp_device { gsp_u32 id, share, target, target2, flags, pad; gsp_u64 size, start, limit; gsp_u32 mode, pad2; };
struct gsp_vaspace { gsp_u32 index, flags; gsp_u64 size, start, limit; gsp_u32 big, pad; gsp_u64 base; };
#define GSP_VASPACE_EXTERNAL 8u         /* IS_EXTERNALLY_OWNED */
struct gsp_group { gsp_u32 error, ecc, vaspace, engine; gsp_u8 plugin, pad[3]; };
struct gsp_ctxshare { gsp_u32 vaspace, flags /* 1: ASYNC */, id; };
/* NV_MEMORY_DESC_PARAMS, NV_CHANNEL_ALLOC_PARAMS */
struct gsp_desc { gsp_u64 at, size; gsp_u32 space, cache; };
enum { GSP_IN_VRAM = 2, GSP_UNCACHED = 1 };  /* ADDR_FBMEM, NV_MEMORY_UNCACHED */
struct gsp_channel {
    gsp_u32 error, buffer;
    gsp_u64 ring;
    gsp_u32 entries, flags, ctxshare, vaspace, userd_memory[8];
    gsp_u64 userd_offset[8];
    gsp_u32 engine, cid, subdevice, ecc;
    struct gsp_desc instance, userd, ramfc, methods;
    gsp_u32 group, internal;
    struct gsp_desc error_at, ecc_at;
    gsp_u32 pid, sub_pid, crypt[14], tpc;
};
#define GSP_CHANNEL_PRIVILEGED (1u << 5)
#define GSP_CHANNEL_ID(n) (((n) & 7) << 8 | (n) >> 3 << 12 | 1u << 21) /* the caller chooses the channel's number */
enum { GSP_INTERNAL_KERNEL = 2, GSP_INTERNAL_NO_NOTIFIERS = 1 << 2 | 1 << 4 };
enum { GSP_ENGINE_GRAPHICS = 1, GSP_ENGINE_COPY0 = 9 }; /* NV2080_ENGINE_TYPE_*; graphics computes, too; ten copy engines in a row */

/* NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS: what engines there are, and in which runlist */
struct gsp_engine { gsp_u32 data[16] /* 2: its type, 3: its runlist */, pbdma[2], fault[2], npbdma; char name[16]; };
struct gsp_engines { gsp_u32 base, n; gsp_u8 more, pad[3]; struct gsp_engine e[32]; };
#define GSP_GET_ENGINES 0x20801112u
/* NV2080_CTRL_INTERNAL_STATIC_GR_GET_INFO_PARAMS: numbers of the first engine by their index (NV0080_CTRL_GR_INFO_INDEX_*) */
struct gsp_gr_info { struct { gsp_u32 index, data; } v[8][58]; };
enum { GR_SM_VERSION = 0xc, GR_WARPS_PER_SM = 0xd, GR_GPCS = 0x14, GR_TPC_PER_GPC = 0x17, GR_SM_PER_TPC = 0x20, GR_SUBCONTEXTS = 0x2c };
#define GSP_GET_GR_INFO 0x20800a2au
/* NV2080_CTRL_INTERNAL_STATIC_GR_GET_GLOBAL_SM_ORDER_PARAMS: which SMs there are, and how many */
struct gsp_sm_order { struct { gsp_u16 sm[240][6], sms, tpcs; } v[8]; };
#define GSP_GET_SM_ORDER 0x20800a22u
/* NV2080_CTRL_INTERNAL_STATIC_GR_GET_CONTEXT_BUFFERS_INFO_PARAMS: the size of each buffer that a context needs */
struct gsp_ctx_info { struct { gsp_u32 size, align; } v[8][26]; };
#define GSP_GET_CTX_INFO 0x20800a32u
/* NV2080_CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE_PARAMS is one number */
#define GSP_GET_METHODS_SIZE 0x20802a08u
/* NV2080_CTRL_GPU_PROMOTE_CTX_PARAMS: the firmware is told of these buffers */
enum { /* NV2080_CTRL_GPU_PROMOTE_CTX_BUFFER_ID_* */
    CTX_MAIN = 0, CTX_PATCH = 2, CTX_BUNDLE = 3, CTX_POOL = 4, CTX_ATTRIBUTE = 5, CTX_RTV = 6, CTX_FECS = 9, CTX_ACCESS = 10, CTX_ALL_ACCESS = 11, CTX_KINDS = 12
};
struct gsp_promoted { gsp_u64 at, va, size; gsp_u32 attr; gsp_u16 id; gsp_u8 initialize, unmapped; };
struct gsp_promote { gsp_u32 engine, client, channel, of, object, memory; gsp_u64 va, size; gsp_u32 n, pad; struct gsp_promoted e[16]; };
#define GSP_PROMOTE_CTX 0x2080012bu
enum { GSP_PROMOTE_VRAM = 4 };          /* NV2080_CTRL_GPU_INITIALIZE_CTX_APERTURE_VIDMEM, GPU_CACHEABLE_NO */
/* NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN: one number; NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS: enable, skip */
#define GSP_GET_TOKEN 0xc36f0108u
#define GSP_SCHEDULE 0xa06c0101u
/* the same for a channel without a group, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE; and which engine it is for, NVA06F_CTRL_CMD_BIND */
#define GSP_SCHEDULE_ONE 0xa06f0103u
#define GSP_BIND 0xa06f0104u
/* NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE: a bit */
#define GSP_GET_PSTATE 0x20802068u

/* NV_VIRTUAL_FUNCTION_DOORBELL: the channel's number, its runlist << 16, and that (RUNLIST_DOORBELL) */
#define GSP_DOORBELL 0xbb0090u
#define GSP_DOORBELL_RUNLIST (1u << 30)
/* USERD (Nvca6fControl) has how far the ring is filled; an entry of the ring (NVCA6F_GP_ENTRY): commands below 1 TB */
enum { GSP_USERD = 512, USERD_PUT = 0x8c };
#define GSP_ENTRY(va, words) ((va) | (gsp_u64)(words) << 42 | 1ull << 41 /* LEVEL_SUBROUTINE, as everybody has it */)
#endif
