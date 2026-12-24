/*
 * switch.h: as much of libnx as deko3d asks for, so that devkitPro's own
 * library, built with its checks on, runs on the machine the tests do.
 * hw_host_dk.c has the functions: memory is the host's, and what is
 * pushed to the GPU is read there for the fences it signals.
 */
#ifndef HOST_SWITCH_H
#define HOST_SWITCH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t  s32;
typedef u32 Result;
typedef u32 Mutex;

#define NX_INLINE static inline
#ifdef __cplusplus
#define NX_CONSTEXPR static constexpr
extern "C" {
#else
#define NX_CONSTEXPR static inline
#endif

#define BIT(n)         (1u << (n))
#define R_SUCCEEDED(r) ((r) == 0)
#define R_FAILED(r)    ((r) != 0)
#define MAKERESULT(module, description) ((((module) & 0x1FF)) | ((description) & 0x1FFF) << 9)
#define Module_LibnxNvidia 348
#define LibnxNvidiaError_Timeout 11
#define GPFIFO_ENTRY_NOT_MAIN    (1u << 9)
#define GPFIFO_ENTRY_NO_PREFETCH (1u << 31)

NX_INLINE void mutexLock(Mutex *m)   { (void)m; }
NX_INLINE void mutexUnlock(Mutex *m) { (void)m; }
NX_INLINE void armDCacheFlush(void *p, size_t n) { (void)p; (void)n; }
NX_INLINE u64  armGetSystemTick(void) { return 0; }
NX_INLINE u64  armTicksToNs(u64 t) { return t; }

typedef struct { u32 unused[4]; } ErrorApplicationConfig;
NX_INLINE void errorApplicationCreate(ErrorApplicationConfig *c, const char *a, const char *b) { (void)c; (void)a; (void)b; }
NX_INLINE void errorApplicationSetNumber(ErrorApplicationConfig *c, u32 n) { (void)c; (void)n; }
NX_INLINE void errorApplicationShow(ErrorApplicationConfig *c) { (void)c; }

/* the kinds of memory, which nothing here looks at */
typedef enum
{
   NvKind_Pitch = 0,
   NvKind_C128_2CR,
   NvKind_C128_MS2_2CR,
   NvKind_C128_MS4_2CR,
   NvKind_C128_MS8_MS16_2CR,
   NvKind_C32_2CRA,
   NvKind_C32_MS2_2CRA,
   NvKind_C32_MS4_2CBR,
   NvKind_C32_MS8_MS16_2CRA,
   NvKind_C64_2CRA,
   NvKind_C64_MS2_2CRA,
   NvKind_C64_MS4_2CBR,
   NvKind_C64_MS8_MS16_2CRA,
   NvKind_Generic_16BX2,
   NvKind_S8,
   NvKind_S8Z24,
   NvKind_S8Z24_2CZ,
   NvKind_S8Z24_MS2_2CZ,
   NvKind_S8Z24_MS4_2CZ,
   NvKind_S8Z24_MS8_2CZ,
   NvKind_S8_2S,
   NvKind_Z16,
   NvKind_Z16_2C,
   NvKind_Z16_2Z,
   NvKind_Z16_MS2_2C,
   NvKind_Z16_MS2_2Z,
   NvKind_Z16_MS4_2C,
   NvKind_Z16_MS4_2Z,
   NvKind_Z16_MS8_2C,
   NvKind_Z16_MS8_2Z,
   NvKind_Z24S8,
   NvKind_Z24S8_2CZ,
   NvKind_Z24S8_MS2_2CZ,
   NvKind_Z24S8_MS4_2CZ,
   NvKind_Z24S8_MS8_2CZ,
   NvKind_ZF32,
   NvKind_ZF32_2CZ,
   NvKind_ZF32_MS2_2CZ,
   NvKind_ZF32_MS4_2CZ,
   NvKind_ZF32_MS8_2CZ,
   NvKind_ZF32_X24S8,
   NvKind_ZF32_X24S8_2CSZV,
   NvKind_ZF32_X24S8_MS2_2CSZV,
   NvKind_ZF32_X24S8_MS4_2CSZV,
   NvKind_ZF32_X24S8_MS8_2CSZV,
   NvKind_Count
} NvKind;

typedef struct
{
   u32 width_align_pixels, height_align_pixels, pixel_squares_by_aliquots, aliquot_total;
   u32 region_byte_multiplier, region_header_size, subregion_header_size;
   u32 subregion_width_align_pixels, subregion_height_align_pixels, subregion_count;
} nvioctl_zcull_info;
typedef struct { u32 num_gpc, num_tpc_per_gpc, sm_arch_warp_count, big_page_size; } nvioctl_gpu_characteristics;
typedef struct { u64 timestamp; u32 info32; u16 info16; u16 status; } NvNotification;
typedef struct { u32 type; u32 info[31]; } NvError;
typedef struct { u32 id, value; } NvFence;
typedef struct { u32 num_fences; NvFence fences[4]; } NvMultiFence;
typedef struct { bool has_init; u32 id, size; void *cpu_addr; } NvMap;
typedef struct { bool has_init; } NvAddressSpace;
typedef struct { bool has_init; u32 num_entries; NvFence fence; } NvGpuChannel;
typedef enum { NvChannelPriority_Low, NvChannelPriority_Medium, NvChannelPriority_High } NvChannelPriority;

Result nvInitialize(void);
void   nvExit(void);
Result nvGpuInit(void);
void   nvGpuExit(void);
Result nvFenceInit(void);
void   nvFenceExit(void);
Result nvMapInit(void);
void   nvMapExit(void);
const nvioctl_gpu_characteristics *nvGpuGetCharacteristics(void);
u32    nvGpuGetZcullCtxSize(void);
const nvioctl_zcull_info *nvGpuGetZcullInfo(void);
Result nvGpuGetTimestamp(u64 *t);

Result nvMapCreate(NvMap *m, void *cpu, u32 size, u32 align, NvKind kind, bool cached);
void   nvMapClose(NvMap *m);
NX_INLINE u32   nvMapGetHandle(const NvMap *m)  { return m->id; }
NX_INLINE u32   nvMapGetId(const NvMap *m)      { return m->id; }
NX_INLINE u32   nvMapGetSize(const NvMap *m)    { return m->size; }
NX_INLINE void *nvMapGetCpuAddr(const NvMap *m) { return m->cpu_addr; }

Result nvAddressSpaceCreate(NvAddressSpace *a, u32 page_size);
void   nvAddressSpaceClose(NvAddressSpace *a);
Result nvAddressSpaceAlloc(NvAddressSpace *a, bool sparse, u64 size, u64 *iova);
Result nvAddressSpaceFree(NvAddressSpace *a, u64 iova, u64 size);
Result nvAddressSpaceMap(NvAddressSpace *a, u32 handle, bool cached, NvKind kind, u64 *iova);
Result nvAddressSpaceMapFixed(NvAddressSpace *a, u32 handle, bool cached, NvKind kind, u64 iova);
Result nvAddressSpaceModify(NvAddressSpace *a, u64 iova, u64 offset, u64 size, NvKind kind);
Result nvAddressSpaceUnmap(NvAddressSpace *a, u64 iova);

Result nvGpuChannelCreate(NvGpuChannel *c, NvAddressSpace *a, NvChannelPriority p);
void   nvGpuChannelClose(NvGpuChannel *c);
Result nvGpuChannelZcullBind(NvGpuChannel *c, u64 iova);
Result nvGpuChannelAppendEntry(NvGpuChannel *c, u64 iova, size_t cmds, u32 flags, u32 threshold);
Result nvGpuChannelKickoff(NvGpuChannel *c);
Result nvGpuChannelGetErrorNotification(NvGpuChannel *c, NvNotification *n);
Result nvGpuChannelGetErrorInfo(NvGpuChannel *c, NvError *e);
u32    nvGpuChannelGetSyncpointId(NvGpuChannel *c);
void   nvGpuChannelGetFence(NvGpuChannel *c, NvFence *f);
void   nvGpuChannelIncrFence(NvGpuChannel *c);
Result nvFenceWait(NvFence *f, s32 timeout_us);
Result nvMultiFenceCreate(NvMultiFence *m, const NvFence *f);
Result nvMultiFenceWait(NvMultiFence *m, s32 timeout_us);

#ifdef __cplusplus
}
#endif
#endif
