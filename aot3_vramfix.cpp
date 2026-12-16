// AOT3 VRAM fix / allocation logger (early-load proxy: XINPUT1_4.dll)
//
// Loaded at process start because AOT3.exe statically imports XINPUT1_4.dll
// (ordinals 2 and 3). Forwards XInput calls to System32\XInput1_4.dll, hooks the
// game's sl.interposer!D3D12CreateDevice import, patches the returned device
// vtable and observes:
//   - CreateHeap          (slot 28) + optional HIGH residency priority
//   - CreateCommittedResource (slot 27)  [log only]
//   - CreatePlacedResource    (slot 29)  [log only]
//   - MakeResident / Evict    (slots 34/35)
//   - SetResidencyPriority    (slot 46)
//
// Reversible: delete XINPUT1_4.dll (and optionally AOT3VRAMFix.exe) from the game folder.
//
// Build (MinGW-w64 x86_64 + .NET Framework 4.8 csc.exe): run build.cmd.
// It builds the DLL, appends the default embedded config block and builds the GUI.

#include <windows.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "pool_policy.h"
#include "stream_trace.h"
#include "build_guard.h"
#include "lod_policy.h"
#include "ini_bool.h"
#include "engine_tweaks.h"
#include "upload_batch.h"
#include "video_release_guard.h"
#include "wait_timing.h"
#include "config_block.h"

// ---- Minimal D3D12 ABI definitions ----
typedef enum {
    D3D12_HEAP_TYPE_DEFAULT = 1,
    D3D12_HEAP_TYPE_UPLOAD = 2,
    D3D12_HEAP_TYPE_READBACK = 3,
    D3D12_HEAP_TYPE_CUSTOM = 4
} D3D12_HEAP_TYPE_X;

typedef struct {
    uint32_t Type;
    uint32_t CPUPageProperty;
    uint32_t MemoryPoolPreference;
    uint32_t CreationNodeMask;
    uint32_t VisibleNodeMask;
} D3D12_HEAP_PROPERTIES_X;

typedef struct {
    uint64_t SizeInBytes;
    D3D12_HEAP_PROPERTIES_X Properties;
    uint64_t Alignment;
    uint32_t Flags;
} D3D12_HEAP_DESC_X;

typedef struct {
    uint32_t Dimension;          // 0 unknown, 1 buffer, 2 tex1d, 3 tex2d, 4 tex3d
    uint64_t Alignment;
    uint64_t Width;
    uint32_t Height;
    uint16_t DepthOrArraySize;
    uint16_t MipLevels;
    uint32_t Format;
    uint32_t SampleCount;
    uint32_t SampleQuality;
    uint32_t Layout;
    uint32_t Flags;
} D3D12_RESOURCE_DESC_X;

typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID_X;
static const GUID_X IID_ID3D12Device1_X = { 0x77acce80, 0x638e, 0x4e65, { 0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e } };
static const GUID_X IID_IDXGIAdapter3_X = { 0x645967A4, 0x1392, 0x4310, { 0xA7, 0x98, 0x80, 0x53, 0xCE, 0x3E, 0x93, 0xFD } };

typedef struct {
    uint64_t Budget;
    uint64_t CurrentUsage;
    uint64_t AvailableForReservation;
    uint64_t CurrentReservation;
} DXGI_QUERY_VIDEO_MEMORY_INFO_X;

#define PRIO_MINIMUM 0x28000000u
#define PRIO_LOW     0x50000000u
#define PRIO_NORMAL  0x78000000u
#define PRIO_HIGH    0xa0010000u
#define PRIO_MAXIMUM 0xc8000000u

#define OBJ_MAX 65536
#define OBJ_HASH_SIZE (1 << 17)

// ---- Globals ----
static HMODULE g_hModule = NULL;
static CRITICAL_SECTION g_lock;
static CRITICAL_SECTION g_logLock;
static FILE* g_log = NULL;
static DWORD g_t0 = 0;
static char g_dirA[MAX_PATH] = {0};
static char g_logPath[MAX_PATH] = {0};
static int g_logLines = 0;
static int g_logFlush = 1;

static int g_enabled = 1;
static char g_mode[32] = "log";
static uint32_t g_prioHigh = PRIO_HIGH;
static uint32_t g_minHeapMB = 192;
static uint32_t g_maxHeapMB = 65536;
static int g_logSetPriority = 1;
static int g_logCreate = 1;
static int g_logResources = 0;
static int g_forcePriority = 0;
static int g_maxStreamChunks = -1;   // -1 = unlimited; N = max 251MiB streaming expansion heaps allowed
static int g_streamChunksCreated = 0;
static int g_streamTrace = 0;         // opt-in bounded streaming transition trace
static int g_workerThreadUnlock = 0;  // opt-in Katana worker thread caps patch
static int g_elideEmptyCopySignals = 0; // opt-in empty CopyQueue Signal elision
static int g_uploadBoundsGuard = 1;   // guarded graphics upload copy (StreamingBudget RE)
static int g_uploadBatchSubmit = 0;   // opt-in: coalesce consecutive command-stream upload submits
static int g_videoReleaseGuard = 0;   // opt-in: guard mfmkvsrcsnk COM release against freed objects
static int g_streamingFenceYield = 1; // 1 ms yield while waiting on model-page fence (Stutter Reduction RE)
static int g_loaderPriorityBoost = 1; // loader thread priority + timer resolution boost (StreamingBudget RE)
static volatile LONG g_elidedEmptyCopySignals = 0;
static volatile LONG g_copySignalCalls = 0;
static volatile LONG g_uploadGuardSafeCopies = 0;
static volatile LONG g_uploadGuardSkipped = 0;
static volatile LONG g_uploadGuardSkippedWrites = 0;
static volatile LONG g_uploadBatchRuns = 0;
static volatile LONG g_uploadBatchCommands = 0;
static volatile LONG g_uploadBatchExecuteCalls = 0;
static volatile LONG g_uploadBatchFallbacks = 0;
static void* g_origUploadBatchThunk = NULL;
static unsigned char* g_mainModuleBase = NULL;
static volatile LONG g_videoGuardCalls = 0;
static volatile LONG g_videoGuardSkipped = 0;
static volatile LONG g_videoGuardState = 0; // 0=not installed, 1=installing, 2=installed, 3=unsupported
static volatile LONG g_sourceReaderHookLogs = 0;
typedef HRESULT (WINAPI *PFN_MFCreateSourceReaderFromByteStream)(void*, void*, void**);
static PFN_MFCreateSourceReaderFromByteStream g_origMFCreateSourceReaderFromByteStream = NULL;
static volatile LONG g_streamingYieldWaits = 0;
static volatile LONG64 g_streamingYieldWaitTicks = 0;
static volatile LONG64 g_streamingYieldWaitMaxTicks = 0;
static volatile LONG64 g_uploadFenceWaitTicks = 0;
static volatile LONG64 g_uploadFenceWaitMaxTicks = 0;
static volatile LONG g_uploadFenceWaitCalls = 0;
static volatile LONG64 g_qpcFreq = 0;
static volatile LONG g_loaderBoostActivations = 0;
static volatile LONG g_loaderBoostRaisedThreads = 0;
static volatile LONG g_loaderBoostTimerRequests = 0;
static volatile LONG g_makeResidentCalls = 0;
static volatile LONG g_evictCalls = 0;
static volatile LONG g_queueExecuteCalls = 0;
static volatile LONG g_graphicsPsoCalls = 0;
static volatile LONG g_computePsoCalls = 0;
static volatile LONG g_loaderBoostActive = 0;
static int g_telemetry = 1;

// Caller histograms for COPY-queue spikes during load/transition bursts.
#define CALLER_BUCKET_COUNT 128
struct CallerBucket {
    volatile LONG64 addr;
    volatile LONG count;
};
static CallerBucket g_execCallers[CALLER_BUCKET_COUNT];
static CallerBucket g_signalCallers[CALLER_BUCKET_COUNT];

static void recordCallerBucket(CallerBucket* table, void* retAddr) {
    if (!retAddr) return;
    const LONG64 target = (LONG64)(uintptr_t)retAddr;
    const unsigned start = (unsigned)(((uintptr_t)retAddr >> 4) * 2654435761u) & (CALLER_BUCKET_COUNT - 1);
    for (unsigned n = 0; n < CALLER_BUCKET_COUNT; ++n) {
        const unsigned i = (start + n) & (CALLER_BUCKET_COUNT - 1);
        LONG64 cur = InterlockedCompareExchange64(&table[i].addr, 0, 0);
        if (cur == target) {
            InterlockedIncrement(&table[i].count);
            return;
        }
        if (cur == 0) {
            LONG64 prev = InterlockedCompareExchange64(&table[i].addr, target, 0);
            if (prev == 0 || prev == target) {
                InterlockedIncrement(&table[i].count);
                return;
            }
        }
    }
}

static void formatTopCallers(CallerBucket* table, char* out, size_t outSize) {
    out[0] = 0;
    if (!outSize) return;
    HMODULE mainMod = GetModuleHandleA(NULL);
    const uintptr_t mainBase = (uintptr_t)mainMod;
    size_t used = 0;
    for (int rank = 0; rank < 6; ++rank) {
        int best = -1;
        LONG bestCount = 0;
        for (int i = 0; i < CALLER_BUCKET_COUNT; ++i) {
            const LONG64 a = InterlockedCompareExchange64(&table[i].addr, 0, 0);
            const LONG c = InterlockedCompareExchange(&table[i].count, 0, 0);
            if (a == 0) continue;
            if (c > bestCount || (c == bestCount && best >= 0 && a < InterlockedCompareExchange64(&table[best].addr, 0, 0))) {
                best = i; bestCount = c;
            }
        }
        if (best < 0 || bestCount == 0) break;
        LONG64 addr = InterlockedCompareExchange64(&table[best].addr, 0, 0);
        // Mark as consumed so the next rank picks the next entry.
        InterlockedExchange64(&table[best].addr, 0);
        if (used < outSize) {
            if (mainBase && (uintptr_t)addr >= mainBase && (uintptr_t)addr < mainBase + 0x5000000ULL) {
                used += (size_t)snprintf(out + used, outSize - used, "%s+0x%llx:%ld",
                                         used ? "," : "", (unsigned long long)((uintptr_t)addr - mainBase), (long)bestCount);
            } else {
                used += (size_t)snprintf(out + used, outSize - used, "%s%p:%ld",
                                         used ? "," : "", (void*)(uintptr_t)addr, (long)bestCount);
            }
        }
    }
}
static StreamTraceStats g_streamTraceStats;
static bool g_streamTraceCapLogged = false;
static PoolMode g_poolMode = PoolMode::Fixed; // legacy default when PoolMode is missing
static int g_poolInitialUnits = 0;      // 0 = keep original
static int g_poolChunkUnits = 0;
static int g_poolLimitUnits = 0;
static GpuBudgetObservation g_gpuBudget = { false, 0, 0 };
static void* g_poolRelay = NULL;
typedef void (*PFN_ApplyQuality)(void* env);
struct LodEnvState {
    void* env;
    float appliedSrc;
    float appliedDst;
};
static PFN_ApplyQuality g_origApplyQuality = NULL;
static float g_lodDistanceScale = kLodScaleDefault;
static LodEnvState g_lodEnvs[128];
static int g_lodEnvCount = 0;
static CRITICAL_SECTION g_lodLock;
static volatile LONG g_lodApplyCount = 0;
static void* g_qualityRelay = NULL;
typedef void (__stdcall *PFN_PoolConfig)(void* src, void* out);
static PFN_PoolConfig g_origPoolConfig = NULL;
typedef uint32_t (__stdcall *PFN_UploadBegin)(void* self, void** outPtr, int mode, uint64_t offset, uint32_t size, uint64_t extra);
typedef int (__stdcall *PFN_UploadEnd)(void* self);
typedef void (__stdcall *PFN_StreamingStep)(void* ring, void* state, void* shared, void* scratch);
static PFN_UploadBegin g_origUploadBegin = NULL;
static PFN_UploadEnd g_origUploadEnd = NULL;
static PFN_StreamingStep g_origStreamingStep = NULL;
static void* g_uploadGuardRelay = NULL;
static void* g_streamingLoopSlot = NULL;

typedef HRESULT (__stdcall *PFN_D3D12CreateDevice)(void* pAdapter, uint32_t MinimumFeatureLevel, const GUID_X* riid, void** ppDevice);
typedef HRESULT (__stdcall *PFN_CreateHeap)(void* This, const D3D12_HEAP_DESC_X* pDesc, const GUID_X* riid, void** ppvHeap);
typedef HRESULT (__stdcall *PFN_CreateCommittedResource)(void* This, const D3D12_HEAP_PROPERTIES_X* pHeapProperties, uint32_t HeapFlags, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t InitialResourceState, const void* pOptimizedClearValue, const GUID_X* riidResource, void** ppvResource);
typedef HRESULT (__stdcall *PFN_CreatePlacedResource)(void* This, void* pHeap, uint64_t HeapOffset, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t InitialResourceState, const void* pOptimizedClearValue, const GUID_X* riid, void** ppvResource);
typedef HRESULT (__stdcall *PFN_SetResidencyPriority)(void* This, uint32_t NumObjects, void* const* ppObjects, const uint32_t* pPriorities);
typedef HRESULT (__stdcall *PFN_MakeResident)(void* This, uint32_t NumObjects, void* const* ppObjects);
typedef HRESULT (__stdcall *PFN_Evict)(void* This, uint32_t NumObjects, void* const* ppObjects);
typedef HRESULT (__stdcall *PFN_CreateCommandQueue)(void* This, const void* pDesc, const GUID_X* riid, void** ppQueue);
typedef HRESULT (__stdcall *PFN_CreatePipelineState)(void* This, const void* pDesc, const GUID_X* riid, void** ppPipelineState);
typedef void (__stdcall *PFN_QueueUpdateTileMappings)(void* This, void* pResource, uint32_t NumResourceRegions, const void* pResourceRegionStartCoordinates,
                                                      const void* pResourceRegionSizes, void* pHeap, uint32_t NumRanges, const void* pRangeFlags,
                                                      const uint32_t* pHeapRangeStartOffsets, const uint32_t* pRangeTileCounts, uint32_t Flags);
typedef void (__stdcall *PFN_QueueCopyTileMappings)(void* This, void* pDstResource, const void* pDstRegionStartCoordinate,
                                                    void* pSrcResource, const void* pSrcRegionStartCoordinate, const void* pRegionSize, uint32_t Flags);
typedef void (__stdcall *PFN_QueueExecuteCommandLists)(void* This, uint32_t NumCommandLists, void* const* ppCommandLists);
typedef HRESULT (__stdcall *PFN_QueueSignal)(void* This, void* pFence, uint64_t Value);
typedef HRESULT (__stdcall *PFN_QueueWait)(void* This, void* pFence, uint64_t Value);
typedef uint64_t (__stdcall *PFN_FenceGetCompletedValue)(void* This);
typedef HRESULT (__stdcall *PFN_FenceSignal)(void* This, uint64_t Value);

struct QueueTrack {
    void* queue;
    void* vt;
    int type;                    // D3D12_COMMAND_LIST_TYPE: 0 direct, 1 bundle, 2 compute, 3 copy
    volatile LONG hasPendingWork;
    void* lastWorkFence;         // only dereferenced when equal to the caller's live fence
    uint64_t lastWorkValue;
    volatile LONG emptyStreak;
};
static QueueTrack g_queueTracks[32];
static volatile LONG g_queueTrackCount = 0;
static void** g_patchedQueueVtables[8];
static int g_patchedQueueVtableCount = 0;

static PFN_D3D12CreateDevice g_origCreateDevice = NULL;
static PFN_CreateHeap g_origCreateHeap = NULL;
static PFN_CreateCommittedResource g_origCreateCommittedResource = NULL;
static PFN_CreatePlacedResource g_origCreatePlacedResource = NULL;
static PFN_SetResidencyPriority g_origSetResidencyPriority = NULL;
static PFN_MakeResident g_origMakeResident = NULL;
static PFN_Evict g_origEvict = NULL;
static PFN_CreateCommandQueue g_origCreateCommandQueue = NULL;
static PFN_CreatePipelineState g_origCreateGraphicsPso = NULL;
static PFN_CreatePipelineState g_origCreateComputePso = NULL;
static PFN_QueueUpdateTileMappings g_origQueueUpdateTileMappings = NULL;
static PFN_QueueCopyTileMappings g_origQueueCopyTileMappings = NULL;
static PFN_QueueExecuteCommandLists g_origQueueExecuteCommandLists = NULL;
static PFN_QueueSignal g_origQueueSignal = NULL;
static PFN_QueueWait g_origQueueWait = NULL;

static void** g_patchedVtables[16];
static int g_patchedVtableCount = 0;
static int g_createDeviceCalls = 0;
static int g_createHeapCalls = 0;
static int g_committedCalls = 0;
static int g_placedCalls = 0;

// Unified object table (heaps + resources), open-addressed hash by pointer.
struct ObjRec {
    void* ptr;
    uint64_t size;      // heap bytes or estimated resource bytes
    uint32_t kind;      // 1 = heap, 2 = committed resource, 3 = placed resource
    uint32_t type;      // heap: D3D12_HEAP_TYPE; resource: Dimension
    uint32_t flags;     // heap flags / resource flags / heap type for committed
    uint32_t fmt;       // resource DXGI format
    uint32_t w, h;      // resource dims
    void* heap;         // owning heap for placed resources (NULL otherwise)
    uint64_t heapOffset;
    uint32_t gen;       // monotonic object generation (0 = unknown)
};
static ObjRec g_objs[OBJ_MAX];
static int g_objHash[OBJ_HASH_SIZE];
static int g_objCount = 0;
static uint32_t g_objGeneration = 0;

static unsigned hashPtr(void* p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 17; x *= 0x9E3779B97F4A7C15ull; x ^= x >> 32;
    return (unsigned)(x & (OBJ_HASH_SIZE - 1));
}

// call with g_lock held. Returns the new generation for this pointer; oldGenOut
// receives the previous generation when an existing pointer is overwritten.
static uint32_t objPut(void* ptr, uint64_t size, uint32_t kind, uint32_t type, uint32_t flags, uint32_t fmt, uint32_t w, uint32_t h,
                       void* heap = NULL, uint64_t heapOffset = 0, uint32_t* oldGenOut = NULL) {
    if (oldGenOut) *oldGenOut = 0;
    if (!ptr) return 0;
    unsigned s = hashPtr(ptr);
    for (int probe = 0; probe < 64; ++probe) {
        int idx = g_objHash[(s + probe) & (OBJ_HASH_SIZE - 1)];
        if (idx == 0) {
            if (g_objCount >= OBJ_MAX) return 0;
            int ni = ++g_objCount; // 1-based
            ObjRec* r = &g_objs[ni - 1];
            ObjectGeneration ng = nextObjectGeneration(g_objGeneration, false);
            r->ptr = ptr; r->size = size; r->kind = kind; r->type = type; r->flags = flags; r->fmt = fmt; r->w = w; r->h = h;
            r->heap = heap; r->heapOffset = heapOffset; r->gen = ng.generation;
            g_objHash[(s + probe) & (OBJ_HASH_SIZE - 1)] = ni;
            return ng.generation;
        }
        ObjRec* r = &g_objs[idx - 1];
        if (r->ptr == ptr) {
            uint32_t oldGen = r->gen;
            ObjectGeneration ng = nextObjectGeneration(g_objGeneration, true);
            r->size = size; r->kind = kind; r->type = type; r->flags = flags; r->fmt = fmt; r->w = w; r->h = h;
            r->heap = heap; r->heapOffset = heapOffset; r->gen = ng.generation;
            if (oldGenOut) *oldGenOut = oldGen;
            return ng.generation;
        }
    }
    return 0;
}

// call with g_lock held
static ObjRec* objFind(void* ptr) {
    if (!ptr) return NULL;
    unsigned s = hashPtr(ptr);
    for (int probe = 0; probe < 64; ++probe) {
        int idx = g_objHash[(s + probe) & (OBJ_HASH_SIZE - 1)];
        if (idx == 0) return NULL;
        ObjRec* r = &g_objs[idx - 1];
        if (r->ptr == ptr) return r;
    }
    return NULL;
}

// ---- Logging ----
static void logmsg(const char* fmt, ...) {
    if (!g_log) return;
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "[%llu] ", (unsigned long long)(GetTickCount64() - g_t0));
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_logLock);
    fputs(buf, g_log);
    fputc('\n', g_log);
    if (g_logFlush || (++g_logLines & 63) == 0) fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

static void logBacktrace(const char* tag) {
    void* frames[24];
    USHORT n = RtlCaptureStackBackTrace(0, 24, frames, NULL);
    for (USHORT i = 0; i < n; ++i) {
        HMODULE hm = NULL;
        char mod[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &hm) && hm) {
            GetModuleFileNameA(hm, mod, MAX_PATH);
            char* slash = strrchr(mod, '\\');
            if (slash) memmove(mod, slash + 1, strlen(slash + 1) + 1);
            logmsg("  BT[%s] #%u %s+0x%llx (%p)", tag, i, mod, (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)hm), frames[i]);
        } else {
            logmsg("  BT[%s] #%u ? (%p)", tag, i, frames[i]);
        }
    }
}

static void fmtGuid(const GUID_X* g, char* out, size_t n) {
    if (!g) { snprintf(out, n, "null"); return; }
    snprintf(out, n, "%08x-%04x-%04x", g->Data1, g->Data2, g->Data3);
}

static void fmtPrio(uint32_t p, char* out, size_t n) {
    if (p == PRIO_MINIMUM) snprintf(out, n, "MINIMUM");
    else if (p == PRIO_LOW) snprintf(out, n, "LOW");
    else if (p == PRIO_NORMAL) snprintf(out, n, "NORMAL");
    else if (p == PRIO_HIGH) snprintf(out, n, "HIGH");
    else if (p == PRIO_MAXIMUM) snprintf(out, n, "MAXIMUM");
    else snprintf(out, n, "0x%08x", p);
}

static uint32_t prioFromName(const char* s) {
    if (!_stricmp(s, "maximum")) return PRIO_MAXIMUM;
    if (!_stricmp(s, "high")) return PRIO_HIGH;
    if (!_stricmp(s, "normal")) return PRIO_NORMAL;
    if (!_stricmp(s, "low")) return PRIO_LOW;
    if (!_stricmp(s, "minimum")) return PRIO_MINIMUM;
    return PRIO_HIGH;
}

static const char* fmtName(uint32_t fmt) {
    switch (fmt) {
        case 0: return "UNKNOWN";
        case 1: case 2: case 3: case 4: return "R32G32B32A32";
        case 10: return "R16G16B16A16_FLOAT"; case 11: return "R16G16B16A16_UNORM";
        case 24: return "R10G10B10A2_UNORM"; case 26: return "R11G11B10_FLOAT";
        case 27: case 28: return "R8G8B8A8_UNORM"; case 29: case 30: return "R8G8B8A8_SRGB";
        case 34: case 35: return "R16G16_FLOAT"; case 40: return "D32_FLOAT";
        case 41: case 42: return "R32_FLOAT"; case 45: case 46: return "D24_UNORM_S8_UINT";
        case 49: case 50: return "R8G8_UNORM"; case 54: case 55: return "R16_FLOAT";
        case 56: case 57: return "R16_UINT"; case 61: case 62: return "R8_UNORM";
        case 71: case 72: return "BC1_UNORM"; case 77: case 78: return "BC3_UNORM";
        case 80: case 81: return "BC4_UNORM"; case 83: case 84: return "BC5_UNORM";
        case 87: case 88: case 91: case 92: return "B8G8R8A8_UNORM";
        case 95: case 96: return "BC6H_UF16"; case 98: case 99: return "BC7_UNORM";
        case 115: return "BC7_UNORM_SRGB";
        default: return "FMT";
    }
}

// approximate bytes per pixel (fraction stored as numerator/denominator via float)
static float fmtBytesPerPixel(uint32_t fmt) {
    switch (fmt) {
        case 1: case 2: case 3: case 4: return 16.0f;
        case 10: case 11: case 12: return 8.0f;
        case 24: case 26: case 27: case 28: case 29: case 30: case 87: case 88: case 91: case 92: return 4.0f;
        case 34: case 35: case 37: case 39: case 41: case 42: case 40: case 45: case 46: return 4.0f;
        case 49: case 50: case 54: case 55: case 56: case 57: case 58: case 59: case 60: return 2.0f / (fmt >= 54 ? 1.0f : 1.0f);
        case 61: case 62: case 63: case 64: case 65: case 66: return 1.0f;
        case 70: case 71: case 72: return 0.5f; // BC1
        case 79: case 80: case 81: return 0.5f; // BC4
        case 76: case 77: case 78: return 1.0f; // BC3
        case 82: case 83: case 84: return 1.0f; // BC5
        case 94: case 95: case 96: return 1.0f; // BC6H
        case 97: case 98: case 99: case 115: return 1.0f; // BC7
        default: return 4.0f;
    }
}

static uint64_t estimateResourceBytes(const D3D12_RESOURCE_DESC_X* d) {
    if (!d) return 0;
    if (d->Dimension == 1) return d->Width; // buffer
    uint64_t w = d->Width, h = d->Height ? d->Height : 1;
    uint32_t array = d->DepthOrArraySize ? d->DepthOrArraySize : 1;
    uint32_t mips = d->MipLevels ? d->MipLevels : 1;
    float bpp = fmtBytesPerPixel(d->Format);
    int block = (d->Format >= 70 && d->Format <= 99) || d->Format == 115; // BC formats
    uint64_t total = 0;
    for (uint32_t m = 0; m < mips; ++m) {
        uint64_t mw = w >> m; if (!mw) mw = 1;
        uint64_t mh = h >> m; if (!mh) mh = 1;
        uint64_t bytes;
        if (block) {
            uint64_t bw = (mw + 3) / 4, bh = (mh + 3) / 4;
            bytes = bw * bh * (bpp < 1.0f ? 8 : 16);
        } else {
            bytes = (uint64_t)(mw * mh * bpp + 0.5f);
        }
        total += bytes * array;
    }
    return total;
}

static const char* dimName(uint32_t d) {
    switch (d) { case 1: return "BUF"; case 2: return "TEX1D"; case 3: return "TEX2D"; case 4: return "TEX3D"; default: return "DIM?"; }
}

// ---- Bounded streaming transition trace (opt-in StreamTrace=1) ----
static const char* traceEventName(StreamTraceKind kind) {
    switch (kind) {
        case StreamTraceKind::HeapCreate: return "HEAP";
        case StreamTraceKind::PlacedResource: return "PLACED";
        case StreamTraceKind::MakeResident: return "RESIDENT";
        case StreamTraceKind::Evict: return "EVICT";
        case StreamTraceKind::CommittedResource: return "COMMITTED";
        default: return "?";
    }
}

static bool traceAccept(const StreamTraceCandidate& c) {
    if (!g_streamTrace) return false;
    bool emit = false;
    bool capNow = false;
    uint32_t emitted = 0, dropped = 0;
    uint32_t counts[(uint32_t)StreamTraceKind::KindCount] = {0, 0, 0, 0, 0};
    EnterCriticalSection(&g_lock);
    emit = g_streamTraceStats.onEvent(true, c);
    if (!emit && g_streamTraceStats.dropped > 0 && !g_streamTraceCapLogged) {
        g_streamTraceCapLogged = true;
        capNow = true;
        emitted = g_streamTraceStats.emitted;
        dropped = g_streamTraceStats.dropped;
        for (uint32_t i = 0; i < (uint32_t)StreamTraceKind::KindCount; ++i) counts[i] = g_streamTraceStats.byKind[i];
    }
    LeaveCriticalSection(&g_lock);
    if (capNow) {
        logmsg("StreamTrace summary: maxRecords=%u emitted=%u dropped=%u heap=%u placed=%u makeRes=%u evict=%u (further events suppressed)",
               kStreamTraceMaxRecords, emitted, dropped, counts[0], counts[1], counts[2], counts[3]);
    }
    return emit;
}

static void traceReuse(const char* ev, void* obj, uint32_t oldGen, uint32_t newGen) {
    if (!g_streamTrace || oldGen == 0 || newGen == 0) return;
    logmsg("TRACE reuse ev=%s tid=%lu obj=%p oldGen=%u gen=%u", ev, (unsigned long)GetCurrentThreadId(), obj, oldGen, newGen);
}

static void traceResidencyEvent(StreamTraceKind kind, uint32_t NumObjects, void* const* ppObjects, HRESULT hr) {
    if (!g_streamTrace || !ppObjects) return;
    const char* ev = traceEventName(kind);
    for (uint32_t i = 0; i < NumObjects; ++i) {
        void* obj = ppObjects[i];
        void* heap = NULL;
        uint64_t off = 0, size = 0;
        uint32_t rkind = 0, dim = 0, fmt = 0, w = 0, h = 0, gen = 0, heapGen = 0;
        EnterCriticalSection(&g_lock);
        ObjRec* r = objFind(obj);
        if (r) {
            heap = r->heap; off = r->heapOffset; size = r->size; rkind = r->kind;
            dim = r->type; fmt = r->fmt; w = r->w; h = r->h; gen = r->gen;
            if (rkind == 1) { heap = obj; heapGen = r->gen; } // heap residency event: heap pointer is the object itself
            else if (r->heap) { ObjRec* h = objFind(r->heap); if (h) heapGen = h->gen; }
        }
        LeaveCriticalSection(&g_lock);
        StreamTraceCandidate c = { kind, true, true, true, size, kStreamTracePoolUnitBytes };
        if (traceAccept(c)) {
            const bool isRes = (rkind == 2 || rkind == 3);
            logmsg("TRACE ev=%s tid=%lu idx=%u/%u obj=%p gen=%u heap=%p heapGen=%u off=0x%llx size=%llu units=%.2f kind=%u dim=%s fmt=%s(%u) wh=%ux%u hr=0x%08x",
                   ev, (unsigned long)GetCurrentThreadId(), i, NumObjects, obj, gen, heap, heapGen, (unsigned long long)off,
                   (unsigned long long)size, (double)size / (double)kStreamTracePoolUnitBytes, rkind,
                   isRes ? dimName(dim) : "-", isRes ? fmtName(fmt) : "-", fmt, w, h, (unsigned)hr);
        }
    }
}

// ---- Priority policy ----
static int shouldPrioritize(const D3D12_HEAP_DESC_X* d, uint64_t firstStreamSize) {
    if (!g_enabled || !d) return 0;
    if (!_stricmp(g_mode, "log")) return 0;
    uint64_t sz = d->SizeInBytes;
    uint32_t type = d->Properties.Type;
    if (!_stricmp(g_mode, "high_all")) return 1;
    if (!_stricmp(g_mode, "high_default")) return type == D3D12_HEAP_TYPE_DEFAULT;
    if (!_stricmp(g_mode, "high_large")) {
        if (type != D3D12_HEAP_TYPE_DEFAULT) return 0;
        uint64_t lo = (uint64_t)g_minHeapMB << 20, hi = (uint64_t)g_maxHeapMB << 20;
        return sz >= lo && sz <= hi;
    }
    if (!_stricmp(g_mode, "high_stream")) {
        if (type != D3D12_HEAP_TYPE_DEFAULT || !firstStreamSize) return 0;
        uint64_t diff = sz > firstStreamSize ? sz - firstStreamSize : firstStreamSize - sz;
        return diff <= (1ull << 20);
    }
    return 0;
}

// call with g_lock held
static uint64_t findFirstStreamSizeLocked(void) {
    for (int i = 0; i < g_objCount; ++i) {
        if (g_objs[i].kind == 1 && g_objs[i].type == D3D12_HEAP_TYPE_DEFAULT && g_objs[i].size >= ((uint64_t)g_minHeapMB << 20) && g_objs[i].size <= ((uint64_t)g_maxHeapMB << 20)) {
            return g_objs[i].size;
        }
    }
    return 0;
}

// ---- Hooks ----
static HRESULT __stdcall Hook_SetResidencyPriority(void* This, uint32_t NumObjects, void* const* ppObjects, const uint32_t* pPriorities) {
    (void)This;
    if (g_logSetPriority) {
        char detail[1024]; detail[0] = 0;
        size_t used = 0;
        for (uint32_t i = 0; i < NumObjects && i < 8 && used < sizeof(detail) - 180; ++i) {
            char pr[24]; fmtPrio(pPriorities ? pPriorities[i] : 0, pr, sizeof(pr));
            EnterCriticalSection(&g_lock);
            ObjRec* r = objFind(ppObjects ? ppObjects[i] : NULL);
            uint64_t sz = r ? r->size : 0; uint32_t ty = r ? r->type : 0; uint32_t kd = r ? r->kind : 0;
            LeaveCriticalSection(&g_lock);
            used += snprintf(detail + used, sizeof(detail) - used, " [%u ptr=%p kind=%u size=%.2fMB type=%u req=%s]", i, ppObjects ? ppObjects[i] : NULL, kd, sz / 1048576.0, ty, pr);
        }
        logmsg("SetResidencyPriority n=%u%s", NumObjects, detail);
    }
    uint32_t local[16];
    const uint32_t* use = pPriorities;
    if (g_forcePriority && NumObjects > 0 && NumObjects <= 16 && ppObjects && pPriorities) {
        int changed = 0;
        for (uint32_t i = 0; i < NumObjects; ++i) {
            local[i] = pPriorities[i];
            EnterCriticalSection(&g_lock);
            ObjRec* r = objFind(ppObjects[i]);
            int match = 0;
            if (r && r->kind == 1) {
                if (!_stricmp(g_mode, "high_all")) match = 1;
                else if (r->type == D3D12_HEAP_TYPE_DEFAULT) {
                    uint64_t lo = (uint64_t)g_minHeapMB << 20, hi = (uint64_t)g_maxHeapMB << 20;
                    match = (_stricmp(g_mode, "high_default") == 0) || (r->size >= lo && r->size <= hi);
                }
            }
            LeaveCriticalSection(&g_lock);
            if (match && pPriorities[i] < g_prioHigh) { local[i] = g_prioHigh; changed = 1; }
        }
        if (changed) use = local;
    }
    HRESULT hr = g_origSetResidencyPriority ? g_origSetResidencyPriority(This, NumObjects, ppObjects, use) : E_FAIL;
    if (g_logSetPriority) logmsg("  -> hr=0x%08x", (unsigned)hr);
    return hr;
}

static void fmtObjList(const char* op, uint32_t NumObjects, void* const* ppObjects) {
    char detail[768]; detail[0] = 0; size_t used = 0;
    for (uint32_t i = 0; i < NumObjects && i < 8 && used < sizeof(detail) - 200; ++i) {
        EnterCriticalSection(&g_lock);
        ObjRec* r = objFind(ppObjects ? ppObjects[i] : NULL);
        uint64_t sz = r ? r->size : 0; uint32_t ty = r ? r->type : 0; uint32_t kd = r ? r->kind : 0; uint32_t fm = r ? r->fmt : 0; uint32_t w = r ? r->w : 0; uint32_t h = r ? r->h : 0;
        LeaveCriticalSection(&g_lock);
        if (r) {
            used += snprintf(detail + used, sizeof(detail) - used, " [%u ptr=%p kind=%u size=%.2fMB dim=%s fmt=%s %ux%u flags=0x%x]", i, ppObjects[i], kd, sz / 1048576.0, dimName(ty), fm ? fmtName(fm) : "-", w, h, r->flags);
        } else {
            used += snprintf(detail + used, sizeof(detail) - used, " [%u ptr=%p unknown]", i, ppObjects ? ppObjects[i] : NULL);
        }
    }
    logmsg("%s n=%u%s", op, NumObjects, detail);
}

static HRESULT __stdcall Hook_MakeResident(void* This, uint32_t NumObjects, void* const* ppObjects) {
    InterlockedIncrement(&g_makeResidentCalls);
    if (g_logSetPriority) fmtObjList("MakeResident", NumObjects, ppObjects);
    HRESULT hr = g_origMakeResident ? g_origMakeResident(This, NumObjects, ppObjects) : E_FAIL;
    if (g_logSetPriority) logmsg("  -> hr=0x%08x", (unsigned)hr);
    traceResidencyEvent(StreamTraceKind::MakeResident, NumObjects, ppObjects, hr);
    return hr;
}

static HRESULT __stdcall Hook_Evict(void* This, uint32_t NumObjects, void* const* ppObjects) {
    InterlockedIncrement(&g_evictCalls);
    if (g_logSetPriority) fmtObjList("Evict", NumObjects, ppObjects);
    HRESULT hr = g_origEvict ? g_origEvict(This, NumObjects, ppObjects) : E_FAIL;
    if (g_logSetPriority) logmsg("  -> hr=0x%08x", (unsigned)hr);
    traceResidencyEvent(StreamTraceKind::Evict, NumObjects, ppObjects, hr);
    return hr;
}

static HRESULT __stdcall Hook_CreateHeap(void* This, const D3D12_HEAP_DESC_X* pDesc, const GUID_X* riid, void** ppvHeap) {
    // Optional cap on 251 MiB streaming expansion heaps (the allocator treats a failed CreateHeap as "no more chunks").
    if (g_maxStreamChunks >= 0 && pDesc && (uint32_t)pDesc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT &&
        pDesc->SizeInBytes == 263192576ull && g_streamChunksCreated >= g_maxStreamChunks) {
        int blockedIdx = ++g_createHeapCalls;
        if (g_logCreate) logmsg("CreateHeap #%d size=251.000MB BLOCKED by MaxStreamChunks=%d (streamChunksCreated=%d) -> E_OUTOFMEMORY",
                                blockedIdx, g_maxStreamChunks, g_streamChunksCreated);
        if (ppvHeap) *ppvHeap = NULL;
        return E_OUTOFMEMORY;
    }
    HRESULT hr = g_origCreateHeap ? g_origCreateHeap(This, pDesc, riid, ppvHeap) : E_FAIL;
    if (SUCCEEDED(hr) && pDesc && (uint32_t)pDesc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT && pDesc->SizeInBytes == 263192576ull) {
        EnterCriticalSection(&g_lock); g_streamChunksCreated++; LeaveCriticalSection(&g_lock);
    }
    int idx; uint64_t firstStream = 0;
    uint32_t heapGen = 0, heapOldGen = 0;
    EnterCriticalSection(&g_lock);
    idx = ++g_createHeapCalls;
    if (SUCCEEDED(hr) && ppvHeap && *ppvHeap && pDesc) {
        heapGen = objPut(*ppvHeap, pDesc->SizeInBytes, 1, (uint32_t)pDesc->Properties.Type, pDesc->Flags, 0, 0, 0, NULL, 0, &heapOldGen);
    }
    firstStream = findFirstStreamSizeLocked();
    LeaveCriticalSection(&g_lock);

    int match = SUCCEEDED(hr) ? shouldPrioritize(pDesc, firstStream) : 0;
    HRESULT phr = E_FAIL; int havePrio = 0;
    if (SUCCEEDED(hr) && match && ppvHeap && *ppvHeap) {
        void* d1 = NULL;
        void** vt = *(void***)This;
        typedef HRESULT (__stdcall *PFN_QI)(void*, const GUID_X*, void**);
        HRESULT qhr = ((PFN_QI)vt[0])(This, &IID_ID3D12Device1_X, &d1);
        if (SUCCEEDED(qhr) && d1) {
            void* obj = *ppvHeap;
            uint32_t prio = g_prioHigh;
            typedef HRESULT (__stdcall *PFN_SRP)(void*, uint32_t, void* const*, const uint32_t*);
            phr = ((PFN_SRP)(*(void***)d1)[46])(d1, 1, &obj, &prio);
            ((void (__stdcall*)(void*))(*(void***)d1)[2])(d1); // Release
            havePrio = 1;
        } else {
            phr = qhr;
        }
    }
    if (g_logCreate) {
        char id[40]; fmtGuid(riid, id, sizeof(id));
        char prbuf[32]; fmtPrio(g_prioHigh, prbuf, sizeof(prbuf));
        if (pDesc) {
            logmsg("CreateHeap #%d size=%llu (%.3fMB) type=%u cpu=%u pool=%u flags=0x%x align=0x%llx riid=%s -> hr=0x%08x%s",
                   idx, (unsigned long long)pDesc->SizeInBytes, pDesc->SizeInBytes / 1048576.0,
                   (unsigned)pDesc->Properties.Type, pDesc->Properties.CPUPageProperty, pDesc->Properties.MemoryPoolPreference,
                   pDesc->Flags, (unsigned long long)pDesc->Alignment, id, (unsigned)hr,
                   match ? " MATCH" : "");
            if (match && havePrio) logmsg("    SetResidencyPriority(%s) -> hr=0x%08x", prbuf, (unsigned)phr);
            else if (match) logmsg("    SetResidencyPriority failed hr=0x%08x", (unsigned)phr);
            char btag[32]; snprintf(btag, sizeof(btag), "heap#%d", idx);
            logBacktrace(btag);
        } else {
            logmsg("CreateHeap #%d pDesc=NULL -> hr=0x%08x", idx, (unsigned)hr);
        }
    }
    if (g_streamTrace && SUCCEEDED(hr) && ppvHeap && *ppvHeap && pDesc) {
        traceReuse("HEAP", *ppvHeap, heapOldGen, heapGen);
        StreamTraceCandidate c = { StreamTraceKind::HeapCreate, true, (uint32_t)pDesc->Properties.Type == D3D12_HEAP_TYPE_DEFAULT,
                                   false, pDesc->SizeInBytes, kStreamTracePoolUnitBytes };
        if (traceAccept(c)) {
            logmsg("TRACE ev=HEAP tid=%lu obj=%p gen=%u heap=%p off=0x0 size=%llu units=%.2f dim=- fmt=- wh=0x0 mips=0 flags=0x%x hr=0x%08x",
                   (unsigned long)GetCurrentThreadId(), *ppvHeap, heapGen, *ppvHeap, (unsigned long long)pDesc->SizeInBytes,
                   (double)pDesc->SizeInBytes / (double)kStreamTracePoolUnitBytes, pDesc->Flags, (unsigned)hr);
        }
    }
    return hr;
}

static HRESULT __stdcall Hook_CreateCommittedResource(void* This, const D3D12_HEAP_PROPERTIES_X* hp, uint32_t heapFlags, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t state, const void* clear, const GUID_X* riid, void** ppv) {
    HRESULT hr = g_origCreateCommittedResource ? g_origCreateCommittedResource(This, hp, heapFlags, pDesc, state, clear, riid, ppv) : E_FAIL;
    uint64_t est = estimateResourceBytes(pDesc);
    int idx = 0;
    uint32_t resGen = 0, resOldGen = 0;
    if (SUCCEEDED(hr) && ppv && *ppv && pDesc) {
        EnterCriticalSection(&g_lock);
        idx = ++g_committedCalls;
        resGen = objPut(*ppv, est, 2, pDesc->Dimension, hp ? hp->Type : 0, pDesc->Format, (uint32_t)pDesc->Width, pDesc->Height, NULL, 0, &resOldGen);
        LeaveCriticalSection(&g_lock);
        traceReuse("COMMITTED", *ppv, resOldGen, resGen);
        if (g_logResources) {
            logmsg("CreateCommittedResource #%d heapType=%u heapFlags=0x%x %s %s(%u) %llux%ux%u mips=%u flags=0x%x layout=%u state=0x%x approx=%.3fMB ptr=%p -> hr=0x%08x",
                   idx, hp ? hp->Type : 0, heapFlags, dimName(pDesc->Dimension), fmtName(pDesc->Format), pDesc->Format,
                   (unsigned long long)pDesc->Width, pDesc->Height, pDesc->DepthOrArraySize, pDesc->MipLevels, pDesc->Flags, pDesc->Layout, state,
                   est / 1048576.0, *ppv, (unsigned)hr);
        }
    } else if (!SUCCEEDED(hr) && g_logResources) {
        logmsg("CreateCommittedResource FAILED %s %s %llux%ux%u -> hr=0x%08x",
               pDesc ? dimName(pDesc->Dimension) : "?", pDesc ? fmtName(pDesc->Format) : "?", pDesc ? (unsigned long long)pDesc->Width : 0ull, pDesc ? pDesc->Height : 0, pDesc ? pDesc->DepthOrArraySize : 0, (unsigned)hr);
    }
    return hr;
}

static HRESULT __stdcall Hook_CreatePlacedResource(void* This, void* pHeap, uint64_t HeapOffset, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t state, const void* clear, const GUID_X* riid, void** ppv) {
    HRESULT hr = g_origCreatePlacedResource ? g_origCreatePlacedResource(This, pHeap, HeapOffset, pDesc, state, clear, riid, ppv) : E_FAIL;
    uint64_t est = estimateResourceBytes(pDesc);
    uint64_t heapSize = 0; uint32_t heapFlags = 0;
    uint32_t resGen = 0, resOldGen = 0, heapGen = 0;
    if (SUCCEEDED(hr) && ppv && *ppv && pDesc) {
        EnterCriticalSection(&g_lock);
        int idx = ++g_placedCalls;
        ObjRec* h = objFind(pHeap);
        if (h) { heapSize = h->size; heapFlags = h->flags; heapGen = h->gen; }
        resGen = objPut(*ppv, est, 3, pDesc->Dimension, pHeap ? 1 : 0, pDesc->Format, (uint32_t)pDesc->Width, pDesc->Height, pHeap, HeapOffset, &resOldGen);
        LeaveCriticalSection(&g_lock);
        if (g_logResources) {
            logmsg("CreatePlacedResource #%d heap=%p(heapSize=%.3fMB heapFlags=0x%x)+0x%llx %s %s(%u) %llux%ux%u mips=%u flags=0x%x approx=%.3fMB ptr=%p -> hr=0x%08x",
                   idx, pHeap, heapSize / 1048576.0, heapFlags, (unsigned long long)HeapOffset,
                   dimName(pDesc->Dimension), fmtName(pDesc->Format), pDesc->Format,
                   (unsigned long long)pDesc->Width, pDesc->Height, pDesc->DepthOrArraySize, pDesc->MipLevels, pDesc->Flags,
                   est / 1048576.0, *ppv, (unsigned)hr);
        }
        if (g_streamTrace) {
            traceReuse("PLACED", *ppv, resOldGen, resGen);
            StreamTraceCandidate c = { StreamTraceKind::PlacedResource, true, true,
                                       isStreamingHeapSize(heapSize, kStreamTracePoolUnitBytes), est, kStreamTracePoolUnitBytes };
            if (traceAccept(c)) {
                logmsg("TRACE ev=PLACED tid=%lu obj=%p gen=%u heap=%p heapGen=%u off=0x%llx heapUnits=%.2f offUnits=%.3f size=%llu dim=%s fmt=%s(%u) wh=%ux%u mips=%u flags=0x%x hr=0x%08x",
                       (unsigned long)GetCurrentThreadId(), *ppv, resGen, pHeap, heapGen, (unsigned long long)HeapOffset,
                       (double)heapSize / (double)kStreamTracePoolUnitBytes, (double)HeapOffset / (double)kStreamTracePoolUnitBytes,
                       (unsigned long long)est, dimName(pDesc->Dimension), fmtName(pDesc->Format), pDesc->Format,
                       (uint32_t)pDesc->Width, pDesc->Height, pDesc->MipLevels, pDesc->Flags, (unsigned)hr);
            }
        }
    }
    return hr;
}

// ---- Optional empty CopyQueue Signal elision (opt-in, adapted from Ryuk94/aot3-thunder-spear, MIT) ----
static QueueTrack* findQueueTrack(void* queue) {
    LONG n = InterlockedCompareExchange(&g_queueTrackCount, 0, 0);
    for (LONG i = 0; i < n; ++i) {
        if (g_queueTracks[i].queue == queue) return &g_queueTracks[i];
    }
    return NULL;
}

static void markQueueWork(void* queue) {
    if (!g_elideEmptyCopySignals) return;
    QueueTrack* t = findQueueTrack(queue);
    if (t) {
        InterlockedExchange(&t->hasPendingWork, 1);
        InterlockedExchange(&t->emptyStreak, 0);
    }
}

static void __stdcall Hook_QueueUpdateTileMappings(void* This, void* pResource, uint32_t NumResourceRegions, const void* pCoords,
                                                   const void* pSizes, void* pHeap, uint32_t NumRanges, const void* pRangeFlags,
                                                   const uint32_t* pHeapOffsets, const uint32_t* pTileCounts, uint32_t Flags) {
    markQueueWork(This);
    if (g_origQueueUpdateTileMappings) g_origQueueUpdateTileMappings(This, pResource, NumResourceRegions, pCoords, pSizes,
                                                                      pHeap, NumRanges, pRangeFlags, pHeapOffsets, pTileCounts, Flags);
}

static void __stdcall Hook_QueueCopyTileMappings(void* This, void* pDst, const void* pDstCoord, void* pSrc,
                                                 const void* pSrcCoord, const void* pSize, uint32_t Flags) {
    markQueueWork(This);
    if (g_origQueueCopyTileMappings) g_origQueueCopyTileMappings(This, pDst, pDstCoord, pSrc, pSrcCoord, pSize, Flags);
}

static void __stdcall Hook_QueueExecuteCommandLists(void* This, uint32_t NumCommandLists, void* const* ppCommandLists) {
    InterlockedIncrement(&g_queueExecuteCalls);
    if (g_loaderBoostActive) recordCallerBucket(g_execCallers, __builtin_return_address(0));
    markQueueWork(This);
    if (g_origQueueExecuteCommandLists) g_origQueueExecuteCommandLists(This, NumCommandLists, ppCommandLists);
}

static HRESULT __stdcall Hook_QueueWait(void* This, void* pFence, uint64_t Value) {
    markQueueWork(This);
    return g_origQueueWait ? g_origQueueWait(This, pFence, Value) : E_FAIL;
}

static HRESULT __stdcall Hook_QueueSignal(void* This, void* pFence, uint64_t Value) {
    InterlockedIncrement(&g_copySignalCalls);
    if (g_loaderBoostActive) recordCallerBucket(g_signalCallers, __builtin_return_address(0));
    QueueTrack* t = (g_elideEmptyCopySignals && pFence) ? findQueueTrack(This) : NULL;
    if (t && t->type == 3) { // D3D12_COMMAND_LIST_TYPE_COPY
        bool hadWork = InterlockedExchange(&t->hasPendingWork, 0) != 0;
        if (hadWork) {
            t->lastWorkFence = pFence;
            t->lastWorkValue = Value;
        } else {
            void* prevFence = t->lastWorkFence;
            const uint64_t prevValue = t->lastWorkValue;
            const bool hasPrev = prevFence != NULL;
            const bool matches = hasPrev && prevFence == pFence;
            uint64_t completed = 0;
            if (matches) {
                PFN_FenceGetCompletedValue getCompleted = (PFN_FenceGetCompletedValue)(*(void***)pFence)[8];
                if (getCompleted) completed = getCompleted(pFence);
            }
            if (shouldElideEmptyCopySignal(true, true, false, hasPrev, matches, completed, prevValue)) {
                PFN_FenceSignal fenceSignal = (PFN_FenceSignal)(*(void***)pFence)[10];
                HRESULT hrc = fenceSignal ? fenceSignal(pFence, Value) : E_FAIL;
                if (SUCCEEDED(hrc)) {
                    LONG e = InterlockedIncrement(&g_elidedEmptyCopySignals);
                    if (e == 1 || e == 1000 || e == 100000 || e == 10000000) {
                        logmsg("ElideEmptyCopySignals: bypassed %ld empty Copy-Queue Signal calls (CPU fence signal)", (long)e);
                    }
                    LONG streak = InterlockedIncrement(&t->emptyStreak);
                    if ((streak & 0x3F) == 0) Sleep(1);
                    else if ((streak & 7) == 0) SwitchToThread();
                    return S_OK;
                }
            } else {
                LONG streak = InterlockedIncrement(&t->emptyStreak);
                if ((streak & 7) == 0) SwitchToThread();
            }
        }
    }
    return g_origQueueSignal ? g_origQueueSignal(This, pFence, Value) : E_FAIL;
}

static void registerCommandQueueForElision(void* pQueue, const void* pDesc) {
    if (!pQueue) return;
    const int type = pDesc ? *(const int32_t*)pDesc : 0;
    void** vt = *(void***)pQueue;
    EnterCriticalSection(&g_lock);
    LONG n = InterlockedCompareExchange(&g_queueTrackCount, 0, 0);
    bool present = false;
    for (LONG i = 0; i < n; ++i) {
        if (g_queueTracks[i].queue == pQueue) { present = true; break; }
    }
    if (!present && n < 32) {
        QueueTrack& t = g_queueTracks[n];
        t.queue = pQueue;
        t.vt = vt;
        t.type = type;
        t.hasPendingWork = 0;
        t.lastWorkFence = NULL;
        t.lastWorkValue = 0;
        t.emptyStreak = 0;
        InterlockedIncrement(&g_queueTrackCount);
    }
    bool vtPatched = false;
    for (int i = 0; i < g_patchedQueueVtableCount; ++i) {
        if (g_patchedQueueVtables[i] == vt) { vtPatched = true; break; }
    }
    if (!vtPatched) {
        DWORD old = 0;
        if (VirtualProtect(&vt[8], sizeof(void*) * 8, PAGE_READWRITE, &old)) { // slots 8..15
            if (!g_origQueueUpdateTileMappings) g_origQueueUpdateTileMappings = (PFN_QueueUpdateTileMappings)vt[8];
            if (!g_origQueueCopyTileMappings) g_origQueueCopyTileMappings = (PFN_QueueCopyTileMappings)vt[9];
            if (!g_origQueueExecuteCommandLists) g_origQueueExecuteCommandLists = (PFN_QueueExecuteCommandLists)vt[10];
            if (!g_origQueueSignal) g_origQueueSignal = (PFN_QueueSignal)vt[14];
            if (!g_origQueueWait) g_origQueueWait = (PFN_QueueWait)vt[15];
            vt[8] = (void*)&Hook_QueueUpdateTileMappings;
            vt[9] = (void*)&Hook_QueueCopyTileMappings;
            vt[10] = (void*)&Hook_QueueExecuteCommandLists;
            vt[14] = (void*)&Hook_QueueSignal;
            vt[15] = (void*)&Hook_QueueWait;
            DWORD tmp = 0; VirtualProtect(&vt[8], sizeof(void*) * 8, old, &tmp);
            if (g_patchedQueueVtableCount < 8) g_patchedQueueVtables[g_patchedQueueVtableCount++] = vt;
            logmsg("Queue vtable patched at %p (UpdateTileMappings/CopyTileMappings/ExecuteCommandLists/Signal/Wait)", vt);
        } else {
            logmsg("Queue vtable VirtualProtect FAILED at %p err=%lu", vt, GetLastError());
        }
    }
    LeaveCriticalSection(&g_lock);
}

static HRESULT __stdcall Hook_CreateCommandQueue(void* This, const void* pDesc, const GUID_X* riid, void** ppQueue) {
    HRESULT hr = g_origCreateCommandQueue ? g_origCreateCommandQueue(This, pDesc, riid, ppQueue) : E_FAIL;
    if (SUCCEEDED(hr) && g_elideEmptyCopySignals && ppQueue && *ppQueue) registerCommandQueueForElision(*ppQueue, pDesc);
    return hr;
}

// UploadBatchSubmit replaces command-stream opcode 0 (0x140bad030, which
// tail-jumps to the upload submitter at 0x140b8bac0). Each opcode 0 command is
// 20 bytes: [u16 opcode=0][u16 pad][u64 commandList][u64 fenceValue]. Consecutive
// opcode 0 commands share one context/fence; when their fence values strictly
// increase, execute the whole run with one ExecuteCommandLists(N) and signal
// only the final fence value. This is experimental: monotone fences preserve
// fence-wait semantics, but merging separate ExecuteCommandLists calls removes
// D3D12 execution boundaries. Dependent lists or Copy-queue state decay may
// behave differently. Keep opt-in and do not extend without proving the lists
// are independent. Any unexpected shape falls back to the original thunk.
typedef void (__stdcall *PFN_UploadBatchThunk)(void*, void*);

static void uploadBatchCallOriginal(void* self, void* ctxPtr) {
    if (g_origUploadBatchThunk) ((PFN_UploadBatchThunk)g_origUploadBatchThunk)(self, ctxPtr);
}

static void uploadBatchFallback(void* self, void* ctxPtr, const char* reason) {
    LONG n = InterlockedIncrement(&g_uploadBatchFallbacks);
    if (n <= 4) logmsg("UploadBatchSubmit: fallback (%s) self=%p ctx=%p", reason, self, ctxPtr);
    uploadBatchCallOriginal(self, ctxPtr);
}

static void __stdcall Hook_UploadBatchCommand(void* self, void* ctxPtr) {
    if (!g_uploadBatchSubmit || !self || !ctxPtr) {
        uploadBatchCallOriginal(self, ctxPtr);
        return;
    }
    uint64_t* ctx = (uint64_t*)ctxPtr;
    void** selfVt = *(void***)self;
    if (!g_mainModuleBase || !selfVt ||
        (uintptr_t)selfVt[6] != (uintptr_t)(g_mainModuleBase + 0xb8bac0)) {
        uploadBatchFallback(self, ctxPtr, "unexpected context vtable");
        return;
    }
    const uint64_t start = ctx[0];
    const uint64_t slotField = ctx[1];
    if (!start || !slotField) {
        uploadBatchCallOriginal(self, ctxPtr);
        return;
    }
    const uint64_t end = *(const uint64_t*)(uintptr_t)(slotField + 8);
    uint64_t scan = start;
    uint32_t count = 0;
    bool hasPrevFence = false;
    uint64_t prevFence = 0;
    uint64_t lastFence = 0;
    while (scan <= end && end - scan >= kUploadBatchCommandBytes) {
        if (*(const uint16_t*)(uintptr_t)scan != 0) break;
        const uint64_t fenceValue = *(const uint64_t*)(uintptr_t)(scan + 12);
        if (!uploadBatchFenceAdvances(hasPrevFence, prevFence, fenceValue)) break;
        hasPrevFence = true;
        prevFence = fenceValue;
        lastFence = fenceValue;
        scan += kUploadBatchCommandBytes;
        ++count;
    }
    if (!uploadBatchWorthwhile(count)) {
        uploadBatchCallOriginal(self, ctxPtr);
        return;
    }
    const unsigned char* selfBytes = (const unsigned char*)self;
    const unsigned char* device = *(const unsigned char* const*)(selfBytes + 8);
    const unsigned char* uploadState = *(const unsigned char* const*)(selfBytes + 0x10);
    if (!device || !uploadState) {
        uploadBatchFallback(self, ctxPtr, "missing context");
        return;
    }
    void* queue = *(void* const*)(device + 0x4290);
    void* fence = *(void* const*)(uploadState + 0x6d0);
    if (!queue || !fence) {
        uploadBatchFallback(self, ctxPtr, "missing queue/fence");
        return;
    }
    void** qvt = *(void***)queue;
    if (!qvt) {
        uploadBatchFallback(self, ctxPtr, "missing queue vtable");
        return;
    }
    PFN_QueueExecuteCommandLists execute = (PFN_QueueExecuteCommandLists)qvt[10];
    PFN_QueueSignal signal = (PFN_QueueSignal)qvt[14];
    if (!execute || !signal) {
        uploadBatchFallback(self, ctxPtr, "missing queue methods");
        return;
    }
    void* batch[kUploadBatchChunkMax];
    uint64_t q = start;
    uint32_t remaining = count;
    LONG executeCalls = 0;
    while (remaining) {
        const uint32_t take = uploadBatchChunkCount(remaining, kUploadBatchChunkMax);
        for (uint32_t i = 0; i < take; ++i) {
            batch[i] = *(void* const*)(uintptr_t)(q + 4);
            q += kUploadBatchCommandBytes;
        }
        execute(queue, take, batch);
        InterlockedIncrement(&g_uploadBatchExecuteCalls);
        ++executeCalls;
        remaining -= take;
    }
    signal(queue, fence, lastFence);
    ctx[0] = scan;
    const LONG runNo = InterlockedIncrement(&g_uploadBatchRuns);
    InterlockedAdd(&g_uploadBatchCommands, (LONG)count);
    if (runNo == 1) {
        logmsg("UploadBatchSubmit: first batch run commands=%u executeCalls=%ld fenceLast=%llu self=%p vtable=%p queue=%p fence=%p",
               count, (long)executeCalls, (unsigned long long)lastFence, self, (void*)selfVt, queue, fence);
    }
}

static int patchUploadBatchSubmit(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    void** table0 = (void**)(base + 0x3cb6db0);
    void** wrapperSlot = (void**)(base + 0x3cb5fc0);
    if ((uintptr_t)*table0 != (uintptr_t)(base + 0xbad030)) {
        logmsg("UploadBatchSubmit: unexpected opcode-0 thunk %p", *table0);
        return 0;
    }
    if ((uintptr_t)*wrapperSlot != (uintptr_t)(base + 0xb8bac0)) {
        logmsg("UploadBatchSubmit: unexpected upload wrapper slot %p", *wrapperSlot);
        return 0;
    }
    g_mainModuleBase = base;
    g_origUploadBatchThunk = *table0;
    DWORD old = 0, tmp = 0;
    if (!VirtualProtect(table0, sizeof(void*), PAGE_READWRITE, &old)) {
        logmsg("UploadBatchSubmit: VirtualProtect failed %lu", GetLastError());
        return 0;
    }
    *table0 = (void*)&Hook_UploadBatchCommand;
    VirtualProtect(table0, sizeof(void*), old, &tmp);
    logmsg("UploadBatchSubmit hook installed: table0=%p origThunk=%p hook=%p wrapper=%p",
           (void*)table0, g_origUploadBatchThunk, (void*)&Hook_UploadBatchCommand, (void*)wrapperSlot);
    return 1;
}

static HRESULT __stdcall Hook_CreateGraphicsPipelineState(void* This, const void* pDesc, const GUID_X* riid, void** ppPipelineState) {
    InterlockedIncrement(&g_graphicsPsoCalls);
    return g_origCreateGraphicsPso ? g_origCreateGraphicsPso(This, pDesc, riid, ppPipelineState) : E_FAIL;
}

static HRESULT __stdcall Hook_CreateComputePipelineState(void* This, const void* pDesc, const GUID_X* riid, void** ppPipelineState) {
    InterlockedIncrement(&g_computePsoCalls);
    return g_origCreateComputePso ? g_origCreateComputePso(This, pDesc, riid, ppPipelineState) : E_FAIL;
}

// ---- Optional worker-thread cap patches (opt-in, target signatures from Ryuk94/aot3-thunder-spear, MIT) ----
static EngineBytePatch makeBytePatch(const char* name, uint32_t rva, const uint8_t* expected, uint8_t expectedLen,
                                     uint8_t writeOffset, const uint8_t* replacement, uint8_t replacementLen) {
    EngineBytePatch p;
    memset(&p, 0, sizeof(p));
    p.name = name;
    p.rva = rva;
    if (expectedLen > sizeof(p.expected)) expectedLen = (uint8_t)sizeof(p.expected);
    if (replacementLen > sizeof(p.replacement)) replacementLen = (uint8_t)sizeof(p.replacement);
    memcpy(p.expected, expected, expectedLen);
    p.expectedLen = expectedLen;
    p.writeOffset = writeOffset;
    memcpy(p.replacement, replacement, replacementLen);
    p.replacementLen = replacementLen;
    return p;
}

static bool applyEngineBytePatch(unsigned char* base, size_t imageSize, const EngineBytePatch& p) {
    if (!verifyBytePatch(base, imageSize, p)) {
        logmsg("WorkerThreadUnlock: signature mismatch for %s (+0x%x), skipped", p.name, p.rva);
        return false;
    }
    unsigned char* addr = base + p.rva + p.writeOffset;
    DWORD old = 0;
    if (!VirtualProtect(addr, p.replacementLen, PAGE_EXECUTE_READWRITE, &old)) {
        logmsg("WorkerThreadUnlock: VirtualProtect failed for %s err=%lu", p.name, GetLastError());
        return false;
    }
    bool ok = applyBytePatch(base, imageSize, p);
    DWORD tmp = 0;
    VirtualProtect(addr, p.replacementLen, old, &tmp);
    if (ok) FlushInstructionCache(GetCurrentProcess(), addr, p.replacementLen);
    return ok;
}

static void applyWorkerThreadPatches(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { logmsg("WorkerThreadUnlock: invalid DOS header"); return; }
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { logmsg("WorkerThreadUnlock: invalid NT header"); return; }
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uint32_t logical = si.dwNumberOfProcessors;
    if (logical < 2) logical = 2;
    const uint32_t pso = targetPsoLoadThreads(logical);
    const uint32_t proc = targetProceduralInitThreads(logical);
    const uint32_t mesh = targetMeshletThreads(logical);
    const uint32_t pct = targetTaskSchedulerPercent(93);
    uint8_t psoBytes[4], procBytes[4], meshBytes[4], pctByte[1];
    memcpy(psoBytes, &pso, 4);
    memcpy(procBytes, &proc, 4);
    memcpy(meshBytes, &mesh, 4);
    pctByte[0] = (uint8_t)pct;

    const uint8_t zero[1] = {0x00};
    const uint8_t expLoadA[8] = {0x83, 0xc0, 0xfe, 0x83, 0xf8, 0x01, 0x72, 0x14};
    const uint8_t expLoadB[8] = {0x83, 0xc0, 0xfe, 0xeb, 0x05, 0xb8, 0x01, 0x00};
    const uint8_t expPso[8] = {0xc7, 0x45, 0xf7, 0x06, 0x00, 0x00, 0x00, 0x48};
    const uint8_t expProc[8] = {0xc7, 0x45, 0xf7, 0x02, 0x00, 0x00, 0x00, 0x48};
    const uint8_t expMesh[8] = {0xc7, 0x45, 0xf7, 0x0c, 0x00, 0x00, 0x00, 0x41};
    const uint8_t expTsA[10] = {0x6b, 0x4d, 0x80, 0x4b, 0xb8, 0x1f, 0x85, 0xeb, 0x51, 0xf7};
    const uint8_t expTsBC[10] = {0x6b, 0x54, 0x24, 0x70, 0x4b, 0xb8, 0x1f, 0x85, 0xeb, 0x51};

    EngineBytePatch patches[8];
    patches[0] = makeBytePatch("ResourceLoad_sub2_a", 0x0845030, expLoadA, 8, 2, zero, 1);
    patches[1] = makeBytePatch("ResourceLoad_sub2_b", 0x0845047, expLoadB, 8, 2, zero, 1);
    patches[2] = makeBytePatch("PsoLoad_count", 0x34a5aa3, expPso, 8, 3, psoBytes, 4);
    patches[3] = makeBytePatch("ProceduralInit_cnt", 0x34a5ade, expProc, 8, 3, procBytes, 4);
    patches[4] = makeBytePatch("MeshletReqload_cnt", 0x34a5b19, expMesh, 8, 3, meshBytes, 4);
    patches[5] = makeBytePatch("TaskSched_75pct_A", 0x34a40f6, expTsA, 10, 3, pctByte, 1);
    patches[6] = makeBytePatch("TaskSched_75pct_B", 0x34b63c9, expTsBC, 10, 4, pctByte, 1);
    patches[7] = makeBytePatch("TaskSched_75pct_C", 0x34c5e49, expTsBC, 10, 4, pctByte, 1);

    int applied = 0;
    for (int i = 0; i < 8; ++i) {
        if (applyEngineBytePatch(base, imageSize, patches[i])) {
            ++applied;
            logmsg("WorkerThreadUnlock: patched %s (+0x%x)", patches[i].name, patches[i].rva);
        }
    }
    logmsg("WorkerThreadUnlock: applied %d/8 patches (logical=%u pso=%u proc=%u meshlet=%u taskPct=%u)",
           applied, logical, pso, proc, mesh, pct);
}

static void patchDeviceVtable(void* iface) {
    if (!iface) return;
    void** vt = *(void***)iface;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_patchedVtableCount; ++i) {
        if (g_patchedVtables[i] == vt) { LeaveCriticalSection(&g_lock); return; }
    }
    const size_t startSlot = g_elideEmptyCopySignals ? 8u : 10u;
    const size_t slotCount = 47u - startSlot;
    DWORD old = 0;
    if (VirtualProtect(&vt[startSlot], sizeof(void*) * slotCount, PAGE_READWRITE, &old)) {
        if (g_elideEmptyCopySignals) {
            if (!g_origCreateCommandQueue) g_origCreateCommandQueue = (PFN_CreateCommandQueue)vt[8];
            vt[8] = (void*)&Hook_CreateCommandQueue;
        }
        if (!g_origCreateGraphicsPso) g_origCreateGraphicsPso = (PFN_CreatePipelineState)vt[10];
        if (!g_origCreateComputePso) g_origCreateComputePso = (PFN_CreatePipelineState)vt[11];
        vt[10] = (void*)&Hook_CreateGraphicsPipelineState;
        vt[11] = (void*)&Hook_CreateComputePipelineState;
        if (!g_origCreateCommittedResource) g_origCreateCommittedResource = (PFN_CreateCommittedResource)vt[27];
        if (!g_origCreateHeap) g_origCreateHeap = (PFN_CreateHeap)vt[28];
        if (!g_origCreatePlacedResource) g_origCreatePlacedResource = (PFN_CreatePlacedResource)vt[29];
        if (!g_origMakeResident) g_origMakeResident = (PFN_MakeResident)vt[34];
        if (!g_origEvict) g_origEvict = (PFN_Evict)vt[35];
        if (!g_origSetResidencyPriority) g_origSetResidencyPriority = (PFN_SetResidencyPriority)vt[46];
        vt[27] = (void*)&Hook_CreateCommittedResource;
        vt[28] = (void*)&Hook_CreateHeap;
        vt[29] = (void*)&Hook_CreatePlacedResource;
        vt[34] = (void*)&Hook_MakeResident;
        vt[35] = (void*)&Hook_Evict;
        vt[46] = (void*)&Hook_SetResidencyPriority;
        DWORD tmp = 0; VirtualProtect(&vt[startSlot], sizeof(void*) * slotCount, old, &tmp);
        if (g_patchedVtableCount < 16) g_patchedVtables[g_patchedVtableCount++] = vt;
        logmsg("vtable patched at %p (Comm=%p Heap=%p Placed=%p MakeRes=%p Evict=%p SetPrio=%p%s)",
               vt, (void*)g_origCreateCommittedResource, (void*)g_origCreateHeap, (void*)g_origCreatePlacedResource, (void*)g_origMakeResident, (void*)g_origEvict, (void*)g_origSetResidencyPriority,
               g_elideEmptyCopySignals ? " +CreateCommandQueue" : "");
    } else {
        logmsg("VirtualProtect FAILED on vtable %p err=%lu", vt, GetLastError());
    }
    LeaveCriticalSection(&g_lock);
}

static void observeLocalGpuBudget(void* pAdapter) {
    GpuBudgetObservation obs = { false, 0, 0 };
    HRESULT qhr = E_FAIL;
    bool queryOk = false;
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
    if (pAdapter) {
        void** vt = *(void***)pAdapter;
        typedef HRESULT (__stdcall *PFN_QI)(void*, const GUID_X*, void**);
        void* adapter3 = NULL;
        qhr = ((PFN_QI)vt[0])(pAdapter, &IID_IDXGIAdapter3_X, &adapter3);
        if (SUCCEEDED(qhr) && adapter3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO_X info;
            memset(&info, 0, sizeof(info));
            void** vt3 = *(void***)adapter3;
            typedef HRESULT (__stdcall *PFN_QVMI)(void*, uint32_t, uint32_t, DXGI_QUERY_VIDEO_MEMORY_INFO_X*);
            HRESULT hr = ((PFN_QVMI)vt3[14])(adapter3, 0, 0, &info);
            ((void (__stdcall*)(void*))vt3[2])(adapter3);
            qhr = hr;
            if (SUCCEEDED(hr)) {
                queryOk = true;
                budgetBytes = info.Budget;
                usageBytes = info.CurrentUsage;
            }
        }
    }
    obs = makeBudgetObservation(queryOk, budgetBytes, usageBytes);
    EnterCriticalSection(&g_lock);
    g_gpuBudget = obs;
    LeaveCriticalSection(&g_lock);
    logmsg("GPU local budget: valid=%d budgetMiB=%u currentUsageMiB=%u (adapter=%p hr=0x%08x)",
           obs.valid ? 1 : 0, obs.budgetMiB, obs.currentUsageMiB, pAdapter, (unsigned)qhr);
}

static HRESULT __stdcall Hook_D3D12CreateDevice(void* pAdapter, uint32_t MinimumFeatureLevel, const GUID_X* riid, void** ppDevice) {
    observeLocalGpuBudget(pAdapter);
    HRESULT hr = g_origCreateDevice ? g_origCreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice) : E_FAIL;
    char id[40]; fmtGuid(riid, id, sizeof(id));
    EnterCriticalSection(&g_lock); g_createDeviceCalls++; LeaveCriticalSection(&g_lock);
    logmsg("D3D12CreateDevice #%d minFL=0x%x riid=%s -> hr=0x%08x dev=%p", g_createDeviceCalls, MinimumFeatureLevel, id, (unsigned)hr, (ppDevice && SUCCEEDED(hr)) ? *ppDevice : NULL);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) patchDeviceVtable(*ppDevice);
    return hr;
}

// ---- Streaming pool config hook (call site 0xb6b7e2 -> 0xb595c0) ----
// 0xb595c0(src=engine config struct, out=allocator config):
//   out+0x0c = multiplier (16 units of 64KB = 1MB)
//   out+0x10 = initial heap size in MB        (original 753)
//   out+0x14 = expansion chunk size in MB    (original 251)
//   out+0x18 = pool limit in MB              (determines how many expansion chunks are pre-created)
static void __stdcall Hook_PoolConfig(void* src, void* out) {
    if (g_origPoolConfig) g_origPoolConfig(src, out);
    if (!out) return;
    int32_t* f = (int32_t*)out;
    int mult = f[0x0c / 4];
    int initial = f[0x10 / 4];
    int chunk = f[0x14 / 4];
    int limit = f[0x18 / 4];
    GpuBudgetObservation budget;
    EnterCriticalSection(&g_lock);
    budget = g_gpuBudget;
    LeaveCriticalSection(&g_lock);
    const char* modeName = g_poolMode == PoolMode::Auto ? "auto" : (g_poolMode == PoolMode::Fixed ? "fixed" : "stock");
    logmsg("PoolConfig: mult=%d initialUnits=%d chunkUnits=%d limitUnits=%d mode=%s budgetValid=%d budgetMiB=%u currentUsageMiB=%u (src=%p out=%p)",
           mult, initial, chunk, limit, modeName, budget.valid ? 1 : 0, budget.budgetMiB, budget.currentUsageMiB, src, out);

    if (g_poolMode == PoolMode::Stock) {
        logmsg("  pool override: stock mode, engine values kept");
        return;
    }

    if (g_poolMode == PoolMode::Auto) {
        const bool inBand = budget.valid && budget.budgetMiB >= 6144 && budget.budgetMiB <= 10240;
        uint32_t selected = selectPoolLimitSigned(limit, 0, PoolMode::Auto, budget.budgetMiB, budget.valid);
        const char* reason = limit <= 0 ? "non-positive stock limitUnits -> stock" : (!budget.valid ? "budget unavailable -> stock" : (inBand ? "supported budget band -> cap" : "budget outside 6144-10240 MiB band -> stock"));
        logmsg("  pool mode auto: selectedLimitUnits=%u (%s)", selected, reason);
        if (selected > 0 && selected < (uint32_t)limit) {
            f[0x18 / 4] = (int32_t)selected;
            logmsg("  cap limitUnits %d -> %u (auto)", limit, selected);
        }
        return;
    }

    // Fixed mode (legacy): overrides only lower the stock values; never increase the pool.
    if (g_poolChunkUnits > 0 && chunk > g_poolChunkUnits) { f[0x14 / 4] = g_poolChunkUnits; logmsg("  cap chunkUnits %d -> %d", chunk, g_poolChunkUnits); }
    if (g_poolInitialUnits > 0 && initial > g_poolInitialUnits) { f[0x10 / 4] = g_poolInitialUnits; logmsg("  cap initialUnits %d -> %d", initial, g_poolInitialUnits); }
    uint32_t selected = selectPoolLimitSigned(limit, g_poolLimitUnits, PoolMode::Fixed, 0, false);
    logmsg("  pool mode fixed: configuredUnits=%d selectedLimitUnits=%u", g_poolLimitUnits, selected);
    if (selected > 0 && selected < (uint32_t)limit) {
        f[0x18 / 4] = (int32_t)selected;
        logmsg("  cap limitUnits %d -> %u (fixed)", limit, selected);
    }
}

static float* findPropertyFloat(void* env, uint32_t hash) {
    if (!env) return NULL;
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return NULL;
    void* map = *(void**)((unsigned char*)env + 0x3a80);
    if (!map) return NULL;
    void* table = *(void**)((unsigned char*)map + 8);
    if (!table) return NULL;
    typedef void* (*PFN_FindProp)(void*, uint32_t);
    PFN_FindProp find = (PFN_FindProp)(base + 0xf8140);
    void* entry = find(table, hash);
    if (!entry) return NULL;
    void* desc = *(void**)entry;
    if (!desc) return NULL;
    uint32_t flags = *(uint32_t*)desc;
    if ((flags & 0x0f000000u) != 0x08000000u) return NULL;
    uint64_t off = *(uint64_t*)((unsigned char*)desc + 0x10);
    uint64_t valueBase = *(uint64_t*)map;
    return (float*)(valueBase + off);
}

static bool lodFloatNear(float a, float b) {
    float d = a - b;
    if (d < 0.0f) d = -d;
    return d <= 0.0001f;
}

static void Hook_ApplyQuality(void* env) {
    float oldSrc = 0.0f, oldDst = 0.0f, newSrc = 0.0f, newDst = 0.0f;
    bool changed = false;
    EnterCriticalSection(&g_lodLock);
    if (g_origApplyQuality) g_origApplyQuality(env);
    if (isLodScaleActive(g_lodDistanceScale) && env) {
        float* src = findPropertyFloat(env, 0x5ce0ce0f);
        float* dst = findPropertyFloat(env, 0x6c143c3b);
        if (src || dst) {
            LodEnvState* rec = NULL;
            for (int i = 0; i < g_lodEnvCount; ++i) {
                if (g_lodEnvs[i].env == env) { rec = &g_lodEnvs[i]; break; }
            }
            if (!rec && g_lodEnvCount < 128) {
                rec = &g_lodEnvs[g_lodEnvCount++];
                rec->env = env;
                rec->appliedSrc = -1.0f;
                rec->appliedDst = -1.0f;
            }
            if (src) {
                const float sv = *src;
                oldSrc = sv;
                if (!(rec && lodFloatNear(sv, rec->appliedSrc))) {
                    if (sv > 0.0f) *src = sv * g_lodDistanceScale;
                    if (rec) rec->appliedSrc = *src;
                    changed = true;
                }
                newSrc = *src;
            }
            if (dst) {
                const float dv = *dst;
                oldDst = dv;
                if (!(rec && lodFloatNear(dv, rec->appliedDst))) {
                    if (dv > 0.0f) *dst = dv * g_lodDistanceScale;
                    if (rec) rec->appliedDst = *dst;
                    changed = true;
                }
                newDst = *dst;
            }
        }
    }
    LeaveCriticalSection(&g_lodLock);
    if (changed) {
        LONG seq = InterlockedIncrement(&g_lodApplyCount);
        if (seq <= 8) {
            logmsg("LodDistanceScale applied: env=%p src %.4f -> %.4f dst %.4f -> %.4f factor=%.3f",
                   env, oldSrc, newSrc, oldDst, newDst, (double)g_lodDistanceScale);
        }
    }
}

static int patchApplyQualityCallSite(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    unsigned char* cs = base + 0x5dd059;
    if (cs[0] != 0xE8) { logmsg("LodDistanceScale hook: call site byte is 0x%02x, not E8", cs[0]); return 0; }
    int32_t rel = 0; memcpy(&rel, cs + 1, 4);
    void* target = cs + 5 + rel;
    void* expected = base + 0x5d8e20;
    if (target != expected) { logmsg("LodDistanceScale hook: call target %p != expected %p", target, expected); return 0; }
    g_origApplyQuality = (PFN_ApplyQuality)expected;
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    void* stub = NULL;
    for (int64_t delta = 0x200000; delta < 0x70000000 && !stub; delta += 0x100000) {
        for (int sign = 1; sign >= -1 && !stub; sign -= 2) {
            uintptr_t cand = ((uintptr_t)base + (uintptr_t)(sign * delta)) & ~(gran - 1);
            if (cand < 0x10000) continue;
            int64_t d = (int64_t)cand - (int64_t)((uintptr_t)cs + 5);
            if (d < INT32_MIN || d > INT32_MAX) continue;
            void* p = VirtualAlloc((void*)cand, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) stub = p;
        }
    }
    if (!stub) { logmsg("LodDistanceScale hook: failed to allocate relay stub"); return 0; }
    unsigned char code[12] = { 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0 };
    uint64_t fn = (uint64_t)(uintptr_t)&Hook_ApplyQuality;
    memcpy(code + 2, &fn, 8);
    memcpy(stub, code, 12);
    int64_t newrel = (int64_t)((uintptr_t)stub - ((uintptr_t)cs + 5));
    if (newrel < INT32_MIN || newrel > INT32_MAX) { logmsg("LodDistanceScale hook: relay out of range"); VirtualFree(stub, 0, MEM_RELEASE); return 0; }
    DWORD old = 0;
    if (!VirtualProtect(cs, 5, PAGE_EXECUTE_READWRITE, &old)) {
        logmsg("LodDistanceScale hook: VirtualProtect failed %lu", GetLastError());
        VirtualFree(stub, 0, MEM_RELEASE);
        return 0;
    }
    int32_t nr = (int32_t)newrel;
    memcpy(cs + 1, &nr, 4);
    DWORD tmp = 0; VirtualProtect(cs, 5, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), cs, 5);
    g_qualityRelay = stub;
    logmsg("LodDistanceScale hook installed: callsite=%p orig=%p hook=%p relay=%p factor=%.3f",
           cs, expected, (void*)&Hook_ApplyQuality, stub, (double)g_lodDistanceScale);
    return 1;
}

static int patchPoolConfigCallSite(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    unsigned char* cs = base + 0xb6b7e2;
    if (cs[0] != 0xE8) { logmsg("PoolConfig hook: call site byte is 0x%02x, not E8", cs[0]); return 0; }
    int32_t rel = 0; memcpy(&rel, cs + 1, 4);
    void* target = cs + 5 + rel;
    void* expected = base + 0xb595c0;
    if (target != expected) { logmsg("PoolConfig hook: call target %p != expected %p", target, expected); return 0; }
    g_origPoolConfig = (PFN_PoolConfig)expected;
    // allocate a relay stub within +-2GB of the call site
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    void* stub = NULL;
    for (int64_t delta = 0x200000; delta < 0x70000000 && !stub; delta += 0x100000) {
        for (int sign = 1; sign >= -1 && !stub; sign -= 2) {
            uintptr_t cand = ((uintptr_t)base + (uintptr_t)(sign * delta)) & ~(gran - 1);
            if (cand < 0x10000) continue;
            int64_t d = (int64_t)cand - (int64_t)((uintptr_t)cs + 5);
            if (d < INT32_MIN || d > INT32_MAX) continue;
            void* p = VirtualAlloc((void*)cand, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) stub = p;
        }
    }
    if (!stub) { logmsg("PoolConfig hook: failed to allocate relay stub"); return 0; }
    unsigned char code[12] = { 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0 };
    uint64_t fn = (uint64_t)(uintptr_t)&Hook_PoolConfig;
    memcpy(code + 2, &fn, 8);
    memcpy(stub, code, 12);
    int64_t newrel = (int64_t)((uintptr_t)stub - ((uintptr_t)cs + 5));
    if (newrel < INT32_MIN || newrel > INT32_MAX) { logmsg("PoolConfig hook: relay out of range"); return 0; }
    DWORD old = 0;
    if (!VirtualProtect(cs, 5, PAGE_EXECUTE_READWRITE, &old)) { logmsg("PoolConfig hook: VirtualProtect failed %lu", GetLastError()); return 0; }
    int32_t nr = (int32_t)newrel;
    memcpy(cs + 1, &nr, 4);
    DWORD tmp = 0; VirtualProtect(cs, 5, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), cs, 5);
    g_poolRelay = stub;
    logmsg("PoolConfig hook installed: callsite=%p orig=%p hook=%p relay=%p", cs, expected, (void*)&Hook_PoolConfig, stub);
    return 1;
}

// ---- Self-contained engine hooks (no dependency on external mods) ----
// UploadBoundsGuard mirrors the guarded replacement of the
// 0x1443891 call to AOT3+0xcf5460 (bulk 0x1c-byte record copy through
// 0xb61dd0 BeginWrite / 0xb62010 EndWrite). The hook checks count against the
// destination capacity and the returned write span before copying.
static void __stdcall Hook_GuardedUpload(void* self, uint32_t count, void* records) {
    if (!self || !records || count == 0) {
        LONG n = InterlockedIncrement(&g_uploadGuardSkipped);
        if (n <= 4) {
            logmsg("UploadBoundsGuard: skipped empty/invalid upload request self=%p count=%u records=%p (seq=%ld)",
                   self, count, records, n);
        }
        return;
    }
    if (!g_origUploadBegin || !g_origUploadEnd) return;
    const uint32_t capacity = *(uint32_t*)((unsigned char*)self + 0x68);
    if (!uploadCopyCountFits(count, capacity)) {
        LONG n = InterlockedIncrement(&g_uploadGuardSkipped);
        if (n <= 4) {
            logmsg("UploadBoundsGuard: count %u exceeds capacity %u bytes; skipping upload self=%p (seq=%ld)",
                   count, capacity, self, n);
        }
        return;
    }
    void* dst = NULL;
    const uint32_t written = g_origUploadBegin(self, &dst, 3, 0, capacity, 0);
    if (written == 0) {
        LONG n = InterlockedIncrement(&g_uploadGuardSkippedWrites);
        if (n <= 4) {
            logmsg("UploadBoundsGuard: BeginWrite returned 0 for count=%u capacity=%u self=%p (seq=%ld)",
                   count, capacity, self, n);
        }
        return;
    }
    if (dst && uploadWriteCoversCopy(written, count)) {
        memcpy(dst, records, (size_t)count * kUploadRecordBytes);
        LONG n = InterlockedIncrement(&g_uploadGuardSafeCopies);
        if (n == 1) {
            logmsg("UploadBoundsGuard: first guarded copy count=%u bytes=%u capacity=%u self=%p",
                   count, written, capacity, self);
        }
    } else {
        LONG n = InterlockedIncrement(&g_uploadGuardSkippedWrites);
        if (n <= 4) {
            logmsg("UploadBoundsGuard: short/null destination (written=%u need=%llu dst=%p count=%u); skipping copy (seq=%ld)",
                   written, (unsigned long long)count * kUploadRecordBytes, dst, count, n);
        }
    }
    g_origUploadEnd(self);
}

static int patchUploadBoundsGuardCallSite(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    static const unsigned char kGuardSig[22] = {
        0x8b, 0x53, 0x4c, 0x4c, 0x8d, 0x83, 0x50, 0x06, 0x00, 0x00, 0x48,
        0x8b, 0x8b, 0x00, 0x0f, 0x00, 0x00, 0xe8, 0xca, 0x1b, 0x8b, 0xff
    };
    unsigned char* cs = base + 0x1443891;
    void* expected = base + 0xcf5460;
    if (memcmp(base + 0x1443880, kGuardSig, sizeof(kGuardSig)) != 0) {
        logmsg("UploadBoundsGuard hook: signature mismatch at callsite");
        return 0;
    }
    if (cs[0] != 0xE8) { logmsg("UploadBoundsGuard hook: call site byte is 0x%02x, not E8", cs[0]); return 0; }
    int32_t rel = 0; memcpy(&rel, cs + 1, 4);
    void* target = cs + 5 + rel;
    if (target != expected) {
        logmsg("UploadBoundsGuard hook: call target %p != expected %p", target, expected);
        return 0;
    }
    g_origUploadBegin = (PFN_UploadBegin)(base + 0xb61dd0);
    g_origUploadEnd = (PFN_UploadEnd)(base + 0xb62010);
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    void* stub = NULL;
    for (int64_t delta = 0x200000; delta < 0x70000000 && !stub; delta += 0x100000) {
        for (int sign = 1; sign >= -1 && !stub; sign -= 2) {
            uintptr_t cand = ((uintptr_t)base + (uintptr_t)(sign * delta)) & ~(gran - 1);
            if (cand < 0x10000) continue;
            int64_t d = (int64_t)cand - (int64_t)((uintptr_t)cs + 5);
            if (d < INT32_MIN || d > INT32_MAX) continue;
            void* p = VirtualAlloc((void*)cand, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) stub = p;
        }
    }
    if (!stub) { logmsg("UploadBoundsGuard hook: failed to allocate relay stub"); return 0; }
    unsigned char code[12] = { 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0 };
    uint64_t fn = (uint64_t)(uintptr_t)&Hook_GuardedUpload;
    memcpy(code + 2, &fn, 8);
    memcpy(stub, code, 12);
    int64_t newrel = (int64_t)((uintptr_t)stub - ((uintptr_t)cs + 5));
    if (newrel < INT32_MIN || newrel > INT32_MAX) { logmsg("UploadBoundsGuard hook: relay out of range"); VirtualFree(stub, 0, MEM_RELEASE); return 0; }
    DWORD old = 0;
    if (!VirtualProtect(cs, 5, PAGE_EXECUTE_READWRITE, &old)) {
        logmsg("UploadBoundsGuard hook: VirtualProtect failed %lu", GetLastError());
        VirtualFree(stub, 0, MEM_RELEASE);
        return 0;
    }
    int32_t nr = (int32_t)newrel;
    memcpy(cs + 1, &nr, 4);
    DWORD tmp = 0; VirtualProtect(cs, 5, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), cs, 5);
    g_uploadGuardRelay = stub;
    logmsg("UploadBoundsGuard hook installed: callsite=%p orig=%p hook=%p relay=%p",
           cs, expected, (void*)&Hook_GuardedUpload, stub);
    return 1;
}

static int64_t queryQpcFreq(void) {
    LONG64 f = InterlockedCompareExchange64(&g_qpcFreq, 0, 0);
    if (f > 0) return f;
    LARGE_INTEGER li;
    if (!QueryPerformanceFrequency(&li) || li.QuadPart <= 0) return 0;
    LONG64 prev = InterlockedCompareExchange64(&g_qpcFreq, li.QuadPart, 0);
    return prev > 0 ? prev : li.QuadPart;
}

static double waitTicksToMillis(int64_t ticks) {
    const int64_t f = queryQpcFreq();
    if (ticks <= 0 || f <= 0) return 0.0;
    return (double)ticks * 1000.0 / (double)f;
}

static void recordWaitTiming(volatile LONG64* totalTicks, volatile LONG64* maxTicks, volatile LONG* calls, int64_t ticks) {
    if (ticks < 0) ticks = 0;
    if (calls) InterlockedIncrement(calls);
    InterlockedExchangeAdd64(totalTicks, ticks);
    LONG64 cur = InterlockedCompareExchange64(maxTicks, 0, 0);
    while (ticks > cur) {
        LONG64 prev = InterlockedCompareExchange64(maxTicks, ticks, cur);
        if (prev == cur) break;
        cur = prev;
    }
}

static void waitStreamingYieldOneMs(void) {
    static HANDLE yieldTimer = NULL;
    HANDLE h = (HANDLE)InterlockedCompareExchangePointer((PVOID volatile*)&yieldTimer, NULL, NULL);
    if (!h) {
        typedef HANDLE (WINAPI *PFN_CreateWaitableTimerExW)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        PFN_CreateWaitableTimerExW createEx = k32 ? (PFN_CreateWaitableTimerExW)GetProcAddress(k32, "CreateWaitableTimerExW") : NULL;
        HANDLE created = NULL;
        if (createEx) created = createEx(NULL, NULL, 2u, 0x100002u); // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        if (!created) created = CreateWaitableTimerW(NULL, FALSE, NULL);
        HANDLE prev = (HANDLE)InterlockedCompareExchangePointer((PVOID volatile*)&yieldTimer, created, NULL);
        if (prev) {
            if (created) CloseHandle(created);
            h = prev;
        } else {
            h = created;
        }
    }
    if (h) {
        LARGE_INTEGER due; due.QuadPart = -10000LL; // 1 ms relative
        if (SetWaitableTimer(h, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(h, 1);
            return;
        }
    }
    Sleep(1);
}

// StreamingFenceYield replaces the 0xb6cc60 worker callback pointer loaded at
// 0xb6b98d. Original 0xb6cc60 spins on a pending type-3 model/upload fence
// inside 0xba8be0; this wrapper keeps the same lock/ring protocol and waits
// 1 ms with a high-resolution waitable timer when the same fence stays pending.
static void __stdcall Hook_StreamingWorkerLoop(void* ctx) {
    if (!ctx || !g_origStreamingStep) return;
    unsigned char* c = (unsigned char*)ctx;
    PSRWLOCK lockEx = (PSRWLOCK)(c + 0xf58);
    PSRWLOCK lockSh = (PSRWLOCK)(c + 0xfa0);
    if (*(volatile char*)(c + 0xf60) != 0) return;
    StreamingFenceWaitState previous = {0, 0, 0, 0, 0};
    do {
        AcquireSRWLockExclusive(lockEx);
        AcquireSRWLockShared(lockSh);
        const uint32_t preHead = *(volatile uint32_t*)(c + 0x6d0);
        const uint32_t preTail = *(volatile uint32_t*)(c + 0x6cc);
        const uint64_t pre100 = *(volatile uint64_t*)(c + 0x100);
        const uint64_t preB8 = *(volatile uint64_t*)(c + 0xb8);
        g_origStreamingStep(c + 0x6c0, c + 0x608, c + 0xa8, c + 0x908);
        const uint32_t postHead = *(volatile uint32_t*)(c + 0x6d0);
        const uint32_t postTail = *(volatile uint32_t*)(c + 0x6cc);
        const uint64_t post100 = *(volatile uint64_t*)(c + 0x100);
        const uint64_t postB8 = *(volatile uint64_t*)(c + 0xb8);
        bool pending = false;
        uint32_t head = 0, tail = 0;
        uint64_t arrayPtr = 0, fencePtr = 0, fenceValue = 0;
        if (preHead == postHead && preTail == postTail && preHead != preTail &&
            preB8 == 0 && postB8 == 0 && post100 == pre100 + 1) {
            const int64_t arr = *(volatile int64_t*)(c + 0x6c0);
            const uint32_t count = *(volatile uint32_t*)(c + 0x6c8);
            if (arr != 0 && count != 0 && count <= 0x100000u) {
                const uint32_t idx = preHead % count;
                unsigned char* elem = (unsigned char*)arr + (size_t)idx * 0x28;
                if (*(volatile int*)elem == 3) {
                    const int64_t fp = *(volatile int64_t*)(elem + 0x10);
                    const int64_t fv = *(volatile int64_t*)(elem + 0x18);
                    if (fp != 0) {
                        pending = true;
                        head = preHead; tail = preTail;
                        arrayPtr = (uint64_t)arr; fencePtr = (uint64_t)fp; fenceValue = (uint64_t)fv;
                    }
                }
            }
        }
        ReleaseSRWLockShared(lockSh);
        const bool shutdown = *(volatile char*)(c + 0xf60) != 0;
        ReleaseSRWLockExclusive(lockEx);
        if (shutdown) return;
        const bool samePending = pending &&
            isRepeatedStreamingFenceWait(previous, head, tail, arrayPtr, fencePtr, fenceValue);
        if (pending) {
            previous.head = head; previous.tail = tail; previous.arrayPtr = arrayPtr;
            previous.fencePtr = fencePtr; previous.fenceValue = fenceValue;
        } else {
            previous = StreamingFenceWaitState{0, 0, 0, 0, 0};
        }
        if (samePending) {
            LONG n = InterlockedIncrement(&g_streamingYieldWaits);
            if (n == 1) {
                logmsg("StreamingFenceYield: first 1 ms wait on pending type-3 fence (head=%u tail=%u fence=%p value=%llu)",
                       head, tail, (void*)(uintptr_t)fencePtr, (unsigned long long)fenceValue);
            }
            LARGE_INTEGER waitStart, waitEnd;
            const bool waitTimed = QueryPerformanceCounter(&waitStart) != 0;
            waitStreamingYieldOneMs();
            if (waitTimed && QueryPerformanceCounter(&waitEnd)) {
                recordWaitTiming(&g_streamingYieldWaitTicks, &g_streamingYieldWaitMaxTicks,
                                 NULL, waitEnd.QuadPart - waitStart.QuadPart);
            }
        }
    } while (*(volatile uint32_t*)(c + 0x6cc) != *(volatile uint32_t*)(c + 0x6d0));
}

static int patchStreamingFenceYield(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    unsigned char* site = base + 0xb6b98d;
    static const unsigned char kLeaToWorker[7] = { 0x48, 0x8d, 0x05, 0xcc, 0x12, 0x00, 0x00 };
    unsigned char* siteNext = site + 7;
    if (memcmp(site, kLeaToWorker, sizeof(kLeaToWorker)) != 0) {
        logmsg("StreamingFenceYield hook: signature mismatch at 0xb6b98d");
        return 0;
    }
    int32_t origRel = 0; memcpy(&origRel, site + 3, 4);
    if (siteNext + origRel != base + 0xb6cc60) {
        logmsg("StreamingFenceYield hook: unexpected worker target %p", siteNext + origRel);
        return 0;
    }
    g_origStreamingStep = (PFN_StreamingStep)(base + 0xba8be0);
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    void* slot = NULL;
    for (int64_t delta = 0x200000; delta < 0x70000000 && !slot; delta += 0x100000) {
        for (int sign = 1; sign >= -1 && !slot; sign -= 2) {
            uintptr_t cand = ((uintptr_t)base + (uintptr_t)(sign * delta)) & ~(gran - 1);
            if (cand < 0x10000) continue;
            int64_t d = (int64_t)cand - (int64_t)(uintptr_t)siteNext;
            if (d < INT32_MIN || d > INT32_MAX) continue;
            void* p = VirtualAlloc((void*)cand, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p) slot = p;
        }
    }
    if (!slot) { logmsg("StreamingFenceYield hook: failed to allocate pointer slot"); return 0; }
    uint64_t fn = (uint64_t)(uintptr_t)&Hook_StreamingWorkerLoop;
    memcpy(slot, &fn, sizeof(fn));
    DWORD slotOld = 0;
    VirtualProtect(slot, sizeof(fn), PAGE_READONLY, &slotOld);
    int64_t newrel = (int64_t)((uintptr_t)slot - (uintptr_t)siteNext);
    if (newrel < INT32_MIN || newrel > INT32_MAX) { logmsg("StreamingFenceYield hook: pointer slot out of range"); VirtualFree(slot, 0, MEM_RELEASE); return 0; }
    unsigned char code[7] = { 0x48, 0x8b, 0x05, 0, 0, 0, 0 };
    int32_t nr = (int32_t)newrel;
    memcpy(code + 3, &nr, 4);
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof(code), PAGE_EXECUTE_READWRITE, &old)) {
        logmsg("StreamingFenceYield hook: VirtualProtect failed %lu", GetLastError());
        VirtualFree(slot, 0, MEM_RELEASE);
        return 0;
    }
    memcpy(site, code, sizeof(code));
    DWORD tmp = 0; VirtualProtect(site, sizeof(code), old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(code));
    g_streamingLoopSlot = slot;
    logmsg("StreamingFenceYield hook installed: site=%p origWorker=%p hook=%p slot=%p",
           site, (void*)(base + 0xb6cc60), (void*)&Hook_StreamingWorkerLoop, slot);
    return 1;
}

// The upload context blocks on a type-3 fence in 0xB8B870 (vtable slot at
// 0x3CB5FA0): it polls GetCompletedValue and calls Sleep(0). Wrapping that one
// slot with QPC measures real blocking wall time without changing the wait.
typedef void (__stdcall *PFN_UploadFenceWait)(void* self, uint64_t value);
static PFN_UploadFenceWait g_origUploadFenceWait = NULL;

static void __stdcall Hook_UploadFenceWait(void* self, uint64_t value) {
    if (!g_origUploadFenceWait) return;
    LARGE_INTEGER waitStart, waitEnd;
    const bool waitTimed = QueryPerformanceCounter(&waitStart) != 0;
    g_origUploadFenceWait(self, value);
    if (waitTimed && QueryPerformanceCounter(&waitEnd)) {
        recordWaitTiming(&g_uploadFenceWaitTicks, &g_uploadFenceWaitMaxTicks,
                         &g_uploadFenceWaitCalls, waitEnd.QuadPart - waitStart.QuadPart);
    }
}

static int patchUploadFenceWaitTiming(void) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(NULL);
    if (!base) return 0;
    unsigned char* fn = base + 0xb8b870;
    void** slot = (void**)(base + 0x3cb5fa0);
    static const unsigned char kWaitPrologue[10] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20
    };
    if (memcmp(fn, kWaitPrologue, sizeof(kWaitPrologue)) != 0) {
        logmsg("UploadFenceWaitTiming: unsupported build (prologue mismatch at 0xb8b870)");
        return 0;
    }
    if ((uintptr_t)*slot != (uintptr_t)fn) {
        logmsg("UploadFenceWaitTiming: unexpected vtable slot target %p (expected %p)", *slot, fn);
        return 0;
    }
    g_origUploadFenceWait = (PFN_UploadFenceWait)(uintptr_t)fn;
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        logmsg("UploadFenceWaitTiming: VirtualProtect failed err=%lu", GetLastError());
        g_origUploadFenceWait = NULL;
        return 0;
    }
    *slot = (void*)&Hook_UploadFenceWait;
    DWORD tmp = 0; VirtualProtect(slot, sizeof(void*), old, &tmp);
    logmsg("UploadFenceWaitTiming hook installed: slot=%p orig=%p hook=%p",
           slot, fn, (void*)&Hook_UploadFenceWait);
    return 1;
}

// LoaderPriorityBoost ports StreamingBudget's monitor thread: during startup and
// load bursts it raises eligible below-normal Katana loader threads to NORMAL,
// requests 1 ms timer resolution when Sleep(1) is coarse, and restores both
// when idle. It operates only on OS thread handles/priorities.
struct BoostedLoaderThread {
    HANDLE handle;
    DWORD tid;
};
static BoostedLoaderThread g_boostedLoaders[32];
static int g_boostedLoaderCount = 0;
static HANDLE g_loaderSampleHandle = NULL;
static DWORD g_loaderSampleTid = 0;
static uint64_t g_loaderPrevCpuTime = 0;
static bool g_loaderHavePrevCpu = false;
static bool g_loaderTimerPeriodActive = false;

typedef HRESULT (WINAPI *PFN_GetThreadDescription)(HANDLE, PWSTR*);
typedef UINT (WINAPI *PFN_TimePeriod)(UINT);
static PFN_GetThreadDescription g_getThreadDescription = NULL;
static PFN_TimePeriod g_timeBeginPeriodFn = NULL;
static PFN_TimePeriod g_timeEndPeriodFn = NULL;

static bool ensureLoaderBoostApis(void) {
    if (!g_getThreadDescription) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32) g_getThreadDescription = (PFN_GetThreadDescription)GetProcAddress(k32, "GetThreadDescription");
    }
    if (!g_timeBeginPeriodFn || !g_timeEndPeriodFn) {
        HMODULE winmm = GetModuleHandleW(L"winmm.dll");
        if (!winmm) winmm = LoadLibraryW(L"winmm.dll");
        if (winmm) {
            if (!g_timeBeginPeriodFn) g_timeBeginPeriodFn = (PFN_TimePeriod)GetProcAddress(winmm, "timeBeginPeriod");
            if (!g_timeEndPeriodFn) g_timeEndPeriodFn = (PFN_TimePeriod)GetProcAddress(winmm, "timeEndPeriod");
        }
    }
    return g_getThreadDescription && g_timeBeginPeriodFn && g_timeEndPeriodFn;
}

static bool isEligibleLoaderName(const wchar_t* name, bool allowKidsts) {
    if (!name) return false;
    if (wcscmp(name, L"AppDefaultResourceLoader") == 0) return true;
    if (!allowKidsts) return false;
    static const wchar_t kPrefix[] = L"KIDSTS[s1:ResourceLoad]";
    const size_t prefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
    if (wcsncmp(name, kPrefix, prefixLen) != 0) return false;
    const wchar_t* p = name + prefixLen;
    if (!*p) return false;
    for (; *p; ++p) {
        if (*p < L'0' || *p > L'9') return false;
    }
    return true;
}

static bool readLoaderThreadCpu(HANDLE h, uint64_t* out) {
    if (!h || !out) return false;
    FILETIME creation, exitTime, kernel, user;
    if (!GetThreadTimes(h, &creation, &exitTime, &kernel, &user)) return false;
    uint64_t k = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    uint64_t u = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
    *out = k + u;
    return true;
}

static void restoreBoostedLoaderThreads(void) {
    for (int i = 0; i < g_boostedLoaderCount; ++i) {
        HANDLE h = g_boostedLoaders[i].handle;
        if (h) {
            if (GetThreadPriority(h) == THREAD_PRIORITY_NORMAL) {
                SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
            }
            CloseHandle(h);
        }
        g_boostedLoaders[i].handle = NULL;
        g_boostedLoaders[i].tid = 0;
    }
    g_boostedLoaderCount = 0;
}

static bool isLoaderAlreadyTracked(DWORD tid) {
    for (int i = 0; i < g_boostedLoaderCount; ++i) {
        if (g_boostedLoaders[i].tid == tid) return true;
    }
    return false;
}

static void scanAndBoostLoaderThreads(bool allowKidsts) {
    if (!g_getThreadDescription) return;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te;
    memset(&te, 0, sizeof(te));
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == selfTid) continue;
            if (isLoaderAlreadyTracked(te.th32ThreadID)) continue;
            HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            if (GetThreadPriority(h) != THREAD_PRIORITY_BELOW_NORMAL) { CloseHandle(h); continue; }
            PWSTR desc = NULL;
            bool eligible = false;
            bool isDefaultLoader = false;
            if (SUCCEEDED(g_getThreadDescription(h, &desc)) && desc) {
                eligible = isEligibleLoaderName(desc, allowKidsts);
                isDefaultLoader = eligible && wcscmp(desc, L"AppDefaultResourceLoader") == 0;
                LocalFree(desc);
            }
            if (!eligible) { CloseHandle(h); continue; }
            if (isDefaultLoader && !g_loaderSampleHandle) {
                HANDLE dup = NULL;
                if (DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup,
                                    THREAD_QUERY_INFORMATION, FALSE, 0) && dup) {
                    g_loaderSampleHandle = dup;
                    g_loaderSampleTid = te.th32ThreadID;
                    g_loaderPrevCpuTime = 0;
                    g_loaderHavePrevCpu = false;
                }
            }
            if (g_boostedLoaderCount < 32 && SetThreadPriority(h, THREAD_PRIORITY_NORMAL)) {
                g_boostedLoaders[g_boostedLoaderCount].handle = h;
                g_boostedLoaders[g_boostedLoaderCount].tid = te.th32ThreadID;
                g_boostedLoaderCount++;
                LONG seq = InterlockedIncrement(&g_loaderBoostRaisedThreads);
                if (seq <= 8) {
                    logmsg("LoaderPriorityBoost: raised loader tid=%lu priority -1 -> 0 (seq=%ld)",
                           (unsigned long)te.th32ThreadID, seq);
                }
            } else {
                CloseHandle(h);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

static bool requestOneMsTimerIfCoarse(void) {
    LARGE_INTEGER freq, start, end;
    if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&start)) return false;
    Sleep(1); Sleep(1); Sleep(1);
    if (!QueryPerformanceCounter(&end)) return false;
    const int64_t delta = end.QuadPart - start.QuadPart;
    // Matches the plugin threshold: three Sleep(1) calls totaling >= 12 ms (~4 ms average).
    if (delta * 1000LL < freq.QuadPart * 12LL) return false;
    if (!g_timeBeginPeriodFn) return false;
    if (g_timeBeginPeriodFn(1) != 0) return false;
    LONG seq = InterlockedIncrement(&g_loaderBoostTimerRequests);
    if (seq == 1) logmsg("LoaderPriorityBoost: Sleep(1) is coarse; timeBeginPeriod(1) active");
    return true;
}

static LONG readVolatileCounter(volatile LONG* p) {
    return p ? InterlockedCompareExchange(p, 0, 0) : 0;
}

static LONG64 readVolatileCounter64(volatile LONG64* p) {
    return p ? InterlockedCompareExchange64(p, 0, 0) : 0;
}

static DWORD WINAPI LoaderPriorityBoostThread(LPVOID) {
    ensureLoaderBoostApis();
    const ULONGLONG startTick = GetTickCount64();
    ULONGLONG prevTick = startTick;
    IO_COUNTERS prevIo;
    memset(&prevIo, 0, sizeof(prevIo));
    bool havePrevIo = GetProcessIoCounters(GetCurrentProcess(), &prevIo) != 0;
    bool active = false;
    bool wasActive = false;
    bool startupPhase = true;
    bool startupExtended = false;
    ULONGLONG startupUntil = 130000ULL;
    ULONGLONG activeUntil = 0;
    ULONGLONG burstStart = 0;
    ULONGLONG cooldownUntil = 0;
    ULONGLONG nextBurstScanAt = 0;
    int scanCount = 0;

    // Per-window diagnostics: lets one gameplay run show whether a transition
    // is dominated by disk I/O, loader CPU, fence waits, upload copies, PSO
    // creation, command submission, or GPU residency churn.
    ULONGLONG winStartTick = 0;
    uint64_t winSamples = 0, winIoBusy = 0, winCpuBusy = 0, winBusy = 0;
    uint64_t winReadBytes = 0, winMaxReadBps = 0, winCpuDelta100ns = 0;
    LONG winSnapRaised = 0, winSnapUploadSafe = 0, winSnapUploadSkip = 0, winSnapFence = 0;
    LONG64 winSnapFenceWaitTicks = 0, winSnapUploadWaitTicks = 0;
    LONG winSnapUploadWaitCalls = 0;
    LONG winSnapCopySignals = 0, winSnapElided = 0, winSnapMakeRes = 0, winSnapEvict = 0;
    LONG winSnapCommitted = 0, winSnapPlaced = 0, winSnapCreateHeap = 0;
    LONG winSnapExecute = 0, winSnapGfxPso = 0, winSnapCompPso = 0;

    for (;;) {
        Sleep(500);
        const ULONGLONG nowTick = GetTickCount64();
        const ULONGLONG elapsed = nowTick - startTick;
        ULONGLONG dtMs = nowTick - prevTick;
        if (dtMs == 0) dtMs = 1;
        prevTick = nowTick;

        IO_COUNTERS io;
        memset(&io, 0, sizeof(io));
        const bool haveIo = GetProcessIoCounters(GetCurrentProcess(), &io) != 0;
        uint64_t readDelta = 0;
        const bool sampleHasIo = havePrevIo && haveIo;
        if (sampleHasIo && io.ReadTransferCount >= prevIo.ReadTransferCount) {
            readDelta = io.ReadTransferCount - prevIo.ReadTransferCount;
        }
        const uint64_t readBps = (sampleHasIo && dtMs >= 1) ? (readDelta * 1000ULL / dtMs) : 0;
        bool ioBusy = false;
        if (sampleHasIo && dtMs >= 1 && dtMs <= 2000) {
            ioBusy = readDelta >= dtMs * 0x20C4AULL; // ~128 MiB/s
        }
        prevIo = io;
        havePrevIo = haveIo;

        bool cpuBusy = false;
        bool sampleCpuValid = false;
        uint64_t sampleCpuDelta100ns = 0;
        if (g_loaderSampleHandle) {
            DWORD exitCode = 0;
            if (GetExitCodeThread(g_loaderSampleHandle, &exitCode) && exitCode != STILL_ACTIVE) {
                CloseHandle(g_loaderSampleHandle);
                g_loaderSampleHandle = NULL;
                g_loaderSampleTid = 0;
                g_loaderHavePrevCpu = false;
                g_loaderPrevCpuTime = 0;
            } else {
                uint64_t cpuNow = 0;
                if (readLoaderThreadCpu(g_loaderSampleHandle, &cpuNow)) {
                    if (g_loaderHavePrevCpu && cpuNow >= g_loaderPrevCpuTime && dtMs >= 1 && dtMs <= 2000) {
                        sampleCpuDelta100ns = cpuNow - g_loaderPrevCpuTime;
                        sampleCpuValid = true;
                        cpuBusy = sampleCpuDelta100ns >= dtMs * 6000ULL; // ~60% of one core
                    }
                    g_loaderPrevCpuTime = cpuNow;
                    g_loaderHavePrevCpu = true;
                }
            }
        }
        const bool busy = ioBusy || cpuBusy;

        if (startupPhase) {
            if (!startupExtended && busy && elapsed >= 125000ULL && elapsed < startupUntil) {
                startupUntil = 150000ULL;
                startupExtended = true;
            }
            if (elapsed >= startupUntil) {
                startupPhase = false;
                active = false;
            } else {
                active = true;
            }
        } else if (!active) {
            if (elapsed >= cooldownUntil && busy) {
                active = true;
                burstStart = elapsed;
                activeUntil = elapsed + 22000ULL;
                scanCount = 0;
            }
        } else {
            if (busy && elapsed >= activeUntil && elapsed - burstStart < 50000ULL) {
                ULONGLONG extended = elapsed + 22000ULL;
                const ULONGLONG maxEnd = burstStart + 50000ULL;
                if (extended > maxEnd) extended = maxEnd;
                if (extended > activeUntil) activeUntil = extended;
            }
            if (elapsed >= activeUntil) {
                active = false;
                cooldownUntil = elapsed + 15000ULL;
            }
        }

        if (active && !wasActive) {
            if (!g_loaderTimerPeriodActive && requestOneMsTimerIfCoarse()) {
                g_loaderTimerPeriodActive = true;
            }
            scanCount = 0;
            nextBurstScanAt = startupPhase ? 4000ULL : elapsed;
            winStartTick = nowTick;
            winSamples = winIoBusy = winCpuBusy = winBusy = 0;
            winReadBytes = winMaxReadBps = winCpuDelta100ns = 0;
            winSnapRaised = readVolatileCounter(&g_loaderBoostRaisedThreads);
            winSnapUploadSafe = readVolatileCounter(&g_uploadGuardSafeCopies);
            winSnapUploadSkip = readVolatileCounter(&g_uploadGuardSkipped) + readVolatileCounter(&g_uploadGuardSkippedWrites);
            winSnapFence = readVolatileCounter(&g_streamingYieldWaits);
            winSnapFenceWaitTicks = readVolatileCounter64(&g_streamingYieldWaitTicks);
            winSnapUploadWaitTicks = readVolatileCounter64(&g_uploadFenceWaitTicks);
            winSnapUploadWaitCalls = readVolatileCounter(&g_uploadFenceWaitCalls);
            winSnapCopySignals = readVolatileCounter(&g_copySignalCalls);
            winSnapElided = readVolatileCounter(&g_elidedEmptyCopySignals);
            winSnapMakeRes = readVolatileCounter(&g_makeResidentCalls);
            winSnapEvict = readVolatileCounter(&g_evictCalls);
            winSnapCommitted = InterlockedCompareExchange((volatile LONG*)&g_committedCalls, 0, 0);
            winSnapPlaced = InterlockedCompareExchange((volatile LONG*)&g_placedCalls, 0, 0);
            winSnapCreateHeap = InterlockedCompareExchange((volatile LONG*)&g_createHeapCalls, 0, 0);
            winSnapExecute = readVolatileCounter(&g_queueExecuteCalls);
            winSnapGfxPso = readVolatileCounter(&g_graphicsPsoCalls);
            winSnapCompPso = readVolatileCounter(&g_computePsoCalls);
            memset(g_execCallers, 0, sizeof(g_execCallers));
            memset(g_signalCallers, 0, sizeof(g_signalCallers));
            InterlockedExchange(&g_loaderBoostActive, 1);
            LONG seq = InterlockedIncrement(&g_loaderBoostActivations);
            if (seq <= 4) {
                logmsg("LoaderPriorityBoost: active window #%ld (%s, elapsedMs=%llu, cpuBusy=%d, ioBusy=%d)",
                       seq, startupPhase ? "startup" : "burst",
                       (unsigned long long)elapsed, cpuBusy ? 1 : 0, ioBusy ? 1 : 0);
            }
        } else if (!active && wasActive) {
            InterlockedExchange(&g_loaderBoostActive, 0);
            restoreBoostedLoaderThreads();
            if (g_loaderTimerPeriodActive && g_timeEndPeriodFn) {
                g_timeEndPeriodFn(1);
                g_loaderTimerPeriodActive = false;
            }
            const ULONGLONG winDur = nowTick > winStartTick ? (nowTick - winStartTick) : 1ULL;
            const double avgReadMiBps = (double)winReadBytes * 1000.0 / (double)winDur / 1048576.0;
            const double maxReadMiBps = (double)winMaxReadBps / 1048576.0;
            const double avgLoaderCpuPct = (double)winCpuDelta100ns / ((double)winDur * 10000.0) * 100.0;
            const LONG dRaised = readVolatileCounter(&g_loaderBoostRaisedThreads) - winSnapRaised;
            const LONG dFence = readVolatileCounter(&g_streamingYieldWaits) - winSnapFence;
            const LONG64 dFenceWaitTicks = readVolatileCounter64(&g_streamingYieldWaitTicks) - winSnapFenceWaitTicks;
            const LONG64 dUploadWaitTicks = readVolatileCounter64(&g_uploadFenceWaitTicks) - winSnapUploadWaitTicks;
            const LONG dUploadWaitCalls = readVolatileCounter(&g_uploadFenceWaitCalls) - winSnapUploadWaitCalls;
            const double fenceWaitMs = waitTicksToMillis(dFenceWaitTicks);
            const double fenceWaitMaxCallMs = waitTicksToMillis(readVolatileCounter64(&g_streamingYieldWaitMaxTicks));
            const double uploadWaitMs = waitTicksToMillis(dUploadWaitTicks);
            const double uploadWaitMaxCallMs = waitTicksToMillis(readVolatileCounter64(&g_uploadFenceWaitMaxTicks));
            const LONG dUploadSafe = readVolatileCounter(&g_uploadGuardSafeCopies) - winSnapUploadSafe;
            const LONG dUploadSkip = (readVolatileCounter(&g_uploadGuardSkipped) + readVolatileCounter(&g_uploadGuardSkippedWrites)) - winSnapUploadSkip;
            const LONG dCopySignals = readVolatileCounter(&g_copySignalCalls) - winSnapCopySignals;
            const LONG dElided = readVolatileCounter(&g_elidedEmptyCopySignals) - winSnapElided;
            const LONG dMakeRes = readVolatileCounter(&g_makeResidentCalls) - winSnapMakeRes;
            const LONG dEvict = readVolatileCounter(&g_evictCalls) - winSnapEvict;
            const LONG dCommitted = InterlockedCompareExchange((volatile LONG*)&g_committedCalls, 0, 0) - winSnapCommitted;
            const LONG dPlaced = InterlockedCompareExchange((volatile LONG*)&g_placedCalls, 0, 0) - winSnapPlaced;
            const LONG dCreateHeap = InterlockedCompareExchange((volatile LONG*)&g_createHeapCalls, 0, 0) - winSnapCreateHeap;
            const LONG dExecute = readVolatileCounter(&g_queueExecuteCalls) - winSnapExecute;
            const LONG dGfxPso = readVolatileCounter(&g_graphicsPsoCalls) - winSnapGfxPso;
            const LONG dCompPso = readVolatileCounter(&g_computePsoCalls) - winSnapCompPso;
            logmsg("LoaderPriorityBoost: window summary durationMs=%llu samples=%llu avgReadMiBps=%.2f maxReadMiBps=%.2f ioBusySamples=%llu cpuBusySamples=%llu busySamples=%llu avgLoaderCpuPct=%.1f raisedDelta=%ld fenceWaitsDelta=%ld fenceWaitMs=%.2f fenceWaitMaxCallMs=%.2f uploadFenceWaitCallsDelta=%ld uploadFenceWaitMs=%.2f uploadFenceWaitMaxCallMs=%.2f uploadSafeDelta=%ld uploadSkipDelta=%ld copySignalsDelta=%ld elidedDelta=%ld makeResidentDelta=%ld evictDelta=%ld committedDelta=%ld placedDelta=%ld createHeapDelta=%ld executeDelta=%ld gfxPsoDelta=%ld computePsoDelta=%ld",
                   (unsigned long long)winDur, (unsigned long long)winSamples, avgReadMiBps, maxReadMiBps,
                   (unsigned long long)winIoBusy, (unsigned long long)winCpuBusy, (unsigned long long)winBusy,
                   avgLoaderCpuPct, dRaised, dFence, fenceWaitMs, fenceWaitMaxCallMs,
                   dUploadWaitCalls, uploadWaitMs, uploadWaitMaxCallMs, dUploadSafe, dUploadSkip, dCopySignals, dElided,
                   dMakeRes, dEvict, dCommitted, dPlaced, dCreateHeap, dExecute, dGfxPso, dCompPso);
            char execTop[512] = {0};
            char sigTop[512] = {0};
            formatTopCallers(g_execCallers, execTop, sizeof(execTop));
            formatTopCallers(g_signalCallers, sigTop, sizeof(sigTop));
            logmsg("LoaderPriorityBoost: callers execute=[%s] signal=[%s]", execTop, sigTop);
            logmsg("LoaderPriorityBoost: idle; restored loader priorities and timer period");
        }

        if (active) {
            winSamples++;
            if (ioBusy) winIoBusy++;
            if (cpuBusy) winCpuBusy++;
            if (busy) winBusy++;
            winReadBytes += readDelta;
            if (readBps > winMaxReadBps) winMaxReadBps = readBps;
            if (sampleCpuValid) winCpuDelta100ns += sampleCpuDelta100ns;
            if (startupPhase) {
                if (elapsed < 20000ULL && scanCount < 5 &&
                    elapsed >= 4000ULL + (ULONGLONG)scanCount * 3000ULL) {
                    scanAndBoostLoaderThreads(true);
                    scanCount++;
                }
            } else if (elapsed >= nextBurstScanAt) {
                // Map/load transitions can spawn new loader threads while the
                // burst is already active; rescan periodically during the burst.
                scanAndBoostLoaderThreads(true);
                scanCount = 1;
                nextBurstScanAt = elapsed + 1000ULL;
            }
        }
        wasActive = active;
    }
    return 0;
}

static void startLoaderPriorityBoostThread(void) {
    HANDLE h = CreateThread(NULL, 0, LoaderPriorityBoostThread, NULL, 0, NULL);
    if (h) {
        CloseHandle(h);
        logmsg("LoaderPriorityBoost thread started");
    } else {
        logmsg("LoaderPriorityBoost thread failed to start err=%lu", GetLastError());
    }
}

// Lightweight 5-second telemetry so a localized in-game dip (e.g. one room)
// can be correlated with PSO/placed/upload/queue/fence activity in one run.
static DWORD WINAPI TelemetryThread(LPVOID) {
    LONG prevFence = readVolatileCounter(&g_streamingYieldWaits);
    LONG64 prevFenceWaitTicks = readVolatileCounter64(&g_streamingYieldWaitTicks);
    LONG prevUploadWaitCalls = readVolatileCounter(&g_uploadFenceWaitCalls);
    LONG64 prevUploadWaitTicks = readVolatileCounter64(&g_uploadFenceWaitTicks);
    LONG prevGfxPso = readVolatileCounter(&g_graphicsPsoCalls);
    LONG prevCompPso = readVolatileCounter(&g_computePsoCalls);
    LONG prevPlaced = InterlockedCompareExchange((volatile LONG*)&g_placedCalls, 0, 0);
    LONG prevCommitted = InterlockedCompareExchange((volatile LONG*)&g_committedCalls, 0, 0);
    LONG prevEvict = readVolatileCounter(&g_evictCalls);
    LONG prevMakeRes = readVolatileCounter(&g_makeResidentCalls);
    LONG prevExecute = readVolatileCounter(&g_queueExecuteCalls);
    LONG prevCopySignals = readVolatileCounter(&g_copySignalCalls);
    LONG prevElided = readVolatileCounter(&g_elidedEmptyCopySignals);
    LONG prevCreateHeap = InterlockedCompareExchange((volatile LONG*)&g_createHeapCalls, 0, 0);
    LONG prevUploadSafe = readVolatileCounter(&g_uploadGuardSafeCopies);
    LONG prevUploadSkip = readVolatileCounter(&g_uploadGuardSkipped) + readVolatileCounter(&g_uploadGuardSkippedWrites);
    LONG prevBatchRuns = readVolatileCounter(&g_uploadBatchRuns);
    LONG prevBatchCmds = readVolatileCounter(&g_uploadBatchCommands);
    LONG prevBatchExecCalls = readVolatileCounter(&g_uploadBatchExecuteCalls);
    LONG prevVideoGuardCalls = readVolatileCounter(&g_videoGuardCalls);
    LONG prevVideoGuardSkipped = readVolatileCounter(&g_videoGuardSkipped);
    LONG prevBoost = readVolatileCounter(&g_loaderBoostActive);
    for (;;) {
        Sleep(5000);
        const LONG curFence = readVolatileCounter(&g_streamingYieldWaits);
        const LONG64 curFenceWaitTicks = readVolatileCounter64(&g_streamingYieldWaitTicks);
        const LONG curUploadWaitCalls = readVolatileCounter(&g_uploadFenceWaitCalls);
        const LONG64 curUploadWaitTicks = readVolatileCounter64(&g_uploadFenceWaitTicks);
        const LONG curGfxPso = readVolatileCounter(&g_graphicsPsoCalls);
        const LONG curCompPso = readVolatileCounter(&g_computePsoCalls);
        const LONG curPlaced = InterlockedCompareExchange((volatile LONG*)&g_placedCalls, 0, 0);
        const LONG curCommitted = InterlockedCompareExchange((volatile LONG*)&g_committedCalls, 0, 0);
        const LONG curEvict = readVolatileCounter(&g_evictCalls);
        const LONG curMakeRes = readVolatileCounter(&g_makeResidentCalls);
        const LONG curExecute = readVolatileCounter(&g_queueExecuteCalls);
        const LONG curCopySignals = readVolatileCounter(&g_copySignalCalls);
        const LONG curElided = readVolatileCounter(&g_elidedEmptyCopySignals);
        const LONG curCreateHeap = InterlockedCompareExchange((volatile LONG*)&g_createHeapCalls, 0, 0);
        const LONG curUploadSafe = readVolatileCounter(&g_uploadGuardSafeCopies);
        const LONG curUploadSkip = readVolatileCounter(&g_uploadGuardSkipped) + readVolatileCounter(&g_uploadGuardSkippedWrites);
        const LONG curBatchRuns = readVolatileCounter(&g_uploadBatchRuns);
        const LONG curBatchCmds = readVolatileCounter(&g_uploadBatchCommands);
        const LONG curBatchExecCalls = readVolatileCounter(&g_uploadBatchExecuteCalls);
        const LONG curVideoGuardCalls = readVolatileCounter(&g_videoGuardCalls);
        const LONG curVideoGuardSkipped = readVolatileCounter(&g_videoGuardSkipped);
        const LONG curBoost = readVolatileCounter(&g_loaderBoostActive);
        const LONG dFence = curFence - prevFence;
        const double dFenceWaitMs = waitTicksToMillis(curFenceWaitTicks - prevFenceWaitTicks);
        const double fenceWaitMaxCallMs = waitTicksToMillis(readVolatileCounter64(&g_streamingYieldWaitMaxTicks));
        const LONG dUploadWaitCalls = curUploadWaitCalls - prevUploadWaitCalls;
        const double dUploadWaitMs = waitTicksToMillis(curUploadWaitTicks - prevUploadWaitTicks);
        const double uploadWaitMaxCallMs = waitTicksToMillis(readVolatileCounter64(&g_uploadFenceWaitMaxTicks));
        const LONG dGfxPso = curGfxPso - prevGfxPso;
        const LONG dCompPso = curCompPso - prevCompPso;
        const LONG dPlaced = curPlaced - prevPlaced;
        const LONG dCommitted = curCommitted - prevCommitted;
        const LONG dEvict = curEvict - prevEvict;
        const LONG dMakeRes = curMakeRes - prevMakeRes;
        const LONG dExecute = curExecute - prevExecute;
        const LONG dCopySignals = curCopySignals - prevCopySignals;
        const LONG dElided = curElided - prevElided;
        const LONG dCreateHeap = curCreateHeap - prevCreateHeap;
        const LONG dUploadSafe = curUploadSafe - prevUploadSafe;
        const LONG dUploadSkip = curUploadSkip - prevUploadSkip;
        const LONG dBatchRuns = curBatchRuns - prevBatchRuns;
        const LONG dBatchCmds = curBatchCmds - prevBatchCmds;
        const LONG dBatchExecCalls = curBatchExecCalls - prevBatchExecCalls;
        const LONG dBatchSavedExec = dBatchCmds - dBatchExecCalls;
        const LONG dBatchSavedSignal = dBatchCmds - dBatchRuns;
        const LONG dVideoGuardCalls = curVideoGuardCalls - prevVideoGuardCalls;
        const LONG dVideoGuardSkipped = curVideoGuardSkipped - prevVideoGuardSkipped;
        if (dFence || dUploadWaitCalls || dGfxPso || dCompPso || dPlaced || dCommitted || dEvict || dMakeRes ||
            dExecute || dCopySignals || dElided || dCreateHeap || dUploadSafe || dUploadSkip ||
            dBatchRuns || dBatchCmds || dVideoGuardCalls || dVideoGuardSkipped || curBoost != prevBoost) {
            logmsg("Telemetry 5s: fenceWaits=%ld fenceWaitMs=%.3f fenceWaitMaxCallMs=%.3f uploadFenceWaits=%ld uploadFenceWaitMs=%.3f uploadFenceWaitMaxCallMs=%.3f gfxPso=%ld computePso=%ld placed=%ld committed=%ld evict=%ld makeResident=%ld execute=%ld copySignals=%ld elided=%ld createHeap=%ld uploadSafe=%ld uploadSkip=%ld boost=%ld batchRuns=%ld batchCmds=%ld batchSavedExec=%ld batchSavedSignal=%ld videoGuardCalls=%ld videoGuardSkipped=%ld",
                   dFence, dFenceWaitMs, fenceWaitMaxCallMs, dUploadWaitCalls, dUploadWaitMs, uploadWaitMaxCallMs,
                   dGfxPso, dCompPso, dPlaced, dCommitted, dEvict, dMakeRes, dExecute,
                   dCopySignals, dElided, dCreateHeap, dUploadSafe, dUploadSkip, curBoost,
                   dBatchRuns, dBatchCmds, dBatchSavedExec, dBatchSavedSignal,
                   dVideoGuardCalls, dVideoGuardSkipped);
        }
        prevFence = curFence; prevFenceWaitTicks = curFenceWaitTicks;
        prevUploadWaitCalls = curUploadWaitCalls; prevUploadWaitTicks = curUploadWaitTicks;
        prevGfxPso = curGfxPso; prevCompPso = curCompPso;
        prevPlaced = curPlaced; prevCommitted = curCommitted; prevEvict = curEvict;
        prevMakeRes = curMakeRes; prevExecute = curExecute; prevCopySignals = curCopySignals;
        prevElided = curElided; prevCreateHeap = curCreateHeap; prevUploadSafe = curUploadSafe;
        prevUploadSkip = curUploadSkip; prevBatchRuns = curBatchRuns; prevBatchCmds = curBatchCmds;
        prevBatchExecCalls = curBatchExecCalls; prevVideoGuardCalls = curVideoGuardCalls;
        prevVideoGuardSkipped = curVideoGuardSkipped; prevBoost = curBoost;
    }
    return 0;
}

static void startTelemetryThread(void) {
    HANDLE h = CreateThread(NULL, 0, TelemetryThread, NULL, 0, NULL);
    if (h) {
        CloseHandle(h);
        logmsg("Telemetry thread started (5 s interval)");
    } else {
        logmsg("Telemetry thread failed to start err=%lu", GetLastError());
    }
}

// ---- Init ----
static bool loadEmbeddedConfig(ConfigBlockSettings* out) {
    if (!out) return false;
    configSetDefaults(out);
    char dllPath[MAX_PATH] = {0};
    if (!GetModuleFileNameA(g_hModule, dllPath, MAX_PATH)) return false;
    HANDLE h = CreateFileA(dllPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    LARGE_INTEGER size;
    if (GetFileSizeEx(h, &size) && size.QuadPart >= (LONGLONG)kConfigBlockBytes) {
        LARGE_INTEGER offset;
        offset.QuadPart = size.QuadPart - (LONGLONG)kConfigBlockBytes;
        if (SetFilePointerEx(h, offset, NULL, FILE_BEGIN)) {
            uint8_t block[kConfigBlockBytes];
            DWORD got = 0;
            if (ReadFile(h, block, (DWORD)kConfigBlockBytes, &got, NULL) && got == kConfigBlockBytes) {
                const char* payload = NULL;
                uint32_t payloadLen = 0;
                if (configValidateBlock(block, kConfigBlockBytes, &payload, &payloadLen)) {
                    ok = configParsePayload(payload, payloadLen, out);
                }
            }
        }
    }
    CloseHandle(h);
    return ok;
}

static void loadConfig(void) {
    ConfigBlockSettings cfg;
    if (!loadEmbeddedConfig(&cfg)) {
        logmsg("Config: embedded block missing/invalid; using defaults");
    } else {
        logmsg("Config: embedded block loaded (v%u)", kConfigFormatVersion);
    }
    g_enabled = cfg.enabled;
    snprintf(g_mode, sizeof(g_mode), "%s", cfg.mode);
    g_prioHigh = prioFromName(cfg.priority);
    g_minHeapMB = cfg.minHeapMB;
    g_maxHeapMB = cfg.maxHeapMB;
    g_logSetPriority = cfg.logSetPriority;
    g_logCreate = cfg.logCreate;
    g_logResources = cfg.logResources;
    g_logFlush = cfg.logFlush;
    g_forcePriority = cfg.forcePriority;
    g_maxStreamChunks = cfg.maxStreamChunks;
    g_streamTrace = cfg.streamTrace;
    g_workerThreadUnlock = cfg.workerThreadUnlock;
    g_elideEmptyCopySignals = cfg.elideEmptyCopySignals;
    g_uploadBoundsGuard = cfg.uploadBoundsGuard;
    g_uploadBatchSubmit = cfg.uploadBatchSubmit;
    g_videoReleaseGuard = cfg.videoReleaseGuard;
    g_streamingFenceYield = cfg.streamingFenceYield;
    g_loaderPriorityBoost = cfg.loaderPriorityBoost;
    g_telemetry = cfg.telemetry;
    g_poolMode = cfg.poolMode;
    g_poolInitialUnits = (int)cfg.poolInitialUnits;
    g_poolChunkUnits = (int)cfg.poolChunkUnits;
    g_poolLimitUnits = (int)cfg.poolLimitUnits;
    g_lodDistanceScale = cfg.lodDistanceScale;
}

static int patchGameImport(int logErrors) {
    HMODULE hMain = GetModuleHandleA(NULL);
    HMODULE hSl = GetModuleHandleA("sl.interposer.dll");
    if (!hMain || !hSl) return 0;
    unsigned char* base = (unsigned char*)hMain;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return -1;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return -1;
    DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!impRva) return -1;
    unsigned char* slBase = (unsigned char*)hSl;
    IMAGE_DOS_HEADER* sdos = (IMAGE_DOS_HEADER*)slBase;
    IMAGE_NT_HEADERS64* snt = (IMAGE_NT_HEADERS64*)(slBase + sdos->e_lfanew);
    uintptr_t slLo = (uintptr_t)slBase, slHi = slLo + snt->OptionalHeader.SizeOfImage;
    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + impRva);
    for (; imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (_stricmp(dll, "sl.interposer.dll") != 0) continue;
        IMAGE_THUNK_DATA64* orig = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA64* iat = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (int i = 0; orig[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(orig[i].u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + (DWORD)orig[i].u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, "D3D12CreateDevice") == 0) {
                void* cur = (void*)iat[i].u1.Function;
                if ((uintptr_t)cur < slLo || (uintptr_t)cur >= slHi) return 0;
                DWORD old = 0;
                if (!VirtualProtect(&iat[i].u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    if (logErrors) logmsg("VirtualProtect IAT failed err=%lu", GetLastError());
                    return -1;
                }
                g_origCreateDevice = (PFN_D3D12CreateDevice)cur;
                iat[i].u1.Function = (uint64_t)&Hook_D3D12CreateDevice;
                DWORD tmp = 0; VirtualProtect(&iat[i].u1.Function, sizeof(void*), old, &tmp);
                logmsg("IAT D3D12CreateDevice patched: slot=%p orig=%p hook=%p (module base %p)", &iat[i].u1.Function, cur, (void*)&Hook_D3D12CreateDevice, base);
                return 1;
            }
        }
        if (logErrors) logmsg("D3D12CreateDevice not found in sl.interposer import list");
        return -1;
    }
    return -1;
}

// VideoReleaseGuard works around the game's WebM/Media Foundation teardown
// crash (observed in mfmkvsrcsnk.dll+0x8f8f): the game releases an MF source
// reader / MKV source while RTWorkQ work is still in flight, and the MKV
// source destructor later calls Release() on an already freed COM pointer.
// After verifying the exact helper bytes in the loaded mfmkvsrcsnk.dll build,
// replace its COM smart-pointer release helper at RVA 0x8F78 with a guarded
// version. Valid pointers take the original release path; invalid/unmapped
// pointers or non-executable Release targets are skipped and logged.
static bool videoGuardRegionOk(const void* addr, size_t length, bool executable) {
    if (!addr || length == 0) return false;
    uint64_t cur = (uint64_t)(uintptr_t)addr;
    uint64_t remain = (uint64_t)length;
    while (remain) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((const void*)(uintptr_t)cur, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
        const bool protOk = executable
            ? videoGuardPageExecutable((uint32_t)mbi.State, (uint32_t)mbi.Protect)
            : videoGuardPageReadable((uint32_t)mbi.State, (uint32_t)mbi.Protect);
        if (!protOk) return false;
        const uint64_t base = (uint64_t)(uintptr_t)mbi.BaseAddress;
        const uint64_t size = (uint64_t)mbi.RegionSize;
        if (!videoGuardRangeFits(cur, remain, base, size)) return false;
        const uint64_t step = base + size - cur;
        if (step >= remain) return true;
        cur += step;
        remain -= step;
    }
    return true;
}

static void __stdcall Hook_MkvSafeRelease(void** field) {
    if (!field) return;
    void* obj = *field;
    if (!obj) return;
    *field = NULL;
    const bool objOk = videoGuardRegionOk(obj, sizeof(void*), false);
    void* vtable = objOk ? *(void**)obj : NULL;
    const bool slotOk = vtable && videoGuardRegionOk((unsigned char*)vtable + 0x10, sizeof(void*), false);
    void* releaseFn = slotOk ? *(void**)((unsigned char*)vtable + 0x10) : NULL;
    const bool releaseOk = releaseFn && videoGuardRegionOk(releaseFn, 1, true);
    const LONG calls = InterlockedIncrement(&g_videoGuardCalls);
    if (!videoGuardShouldRelease(objOk, slotOk, releaseOk)) {
        const LONG skipped = InterlockedIncrement(&g_videoGuardSkipped);
        if (skipped <= 4) {
            logmsg("VideoReleaseGuard: skipped invalid COM release #%ld field=%p obj=%p objReadable=%d vtable=%p slotReadable=%d release=%p releaseExecutable=%d",
                   (long)skipped, (void*)field, obj, objOk ? 1 : 0, vtable, slotOk ? 1 : 0,
                   releaseFn, releaseOk ? 1 : 0);
        }
        return;
    }
    if (calls == 1) {
        logmsg("VideoReleaseGuard: first guarded COM release field=%p obj=%p vtable=%p release=%p",
               (void*)field, obj, vtable, releaseFn);
    }
    typedef void (__stdcall *PFN_MkvRelease)(void*);
    ((PFN_MkvRelease)(uintptr_t)releaseFn)(obj);
}

static int ensureVideoReleaseGuard(void) {
    if (!g_videoReleaseGuard) return 0;
    const LONG state = InterlockedCompareExchange(&g_videoGuardState, 1, 0);
    if (state == 2) return 1;
    if (state != 0) return 0;
    HMODULE mod = GetModuleHandleW(L"mfmkvsrcsnk.dll");
    if (!mod) {
        InterlockedCompareExchange(&g_videoGuardState, 0, 1);
        return 0;
    }
    unsigned char* mbase = (unsigned char*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)mbase;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        InterlockedExchange(&g_videoGuardState, 3);
        logmsg("VideoReleaseGuard skipped: invalid mfmkvsrcsnk.dll DOS header");
        return 0;
    }
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(mbase + dos->e_lfanew);
    static const unsigned char kMkvReleaseHelperSig[39] = {
        0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xD1, 0x33, 0xC0, 0x48, 0x8B, 0x09, 0x48,
        0x85, 0xC9, 0x74, 0x10, 0x48, 0x89, 0x02, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40,
        0x10, 0xE8, 0x78, 0xC0, 0x0A, 0x00, 0x90, 0x48, 0x83, 0xC4, 0x28, 0xC3, 0xCC
    };
    const uint32_t helperRva = 0x8F78u;
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.SizeOfImage < helperRva + (uint32_t)sizeof(kMkvReleaseHelperSig)) {
        InterlockedExchange(&g_videoGuardState, 3);
        logmsg("VideoReleaseGuard skipped: unexpected mfmkvsrcsnk.dll headers");
        return 0;
    }
    unsigned char* fn = mbase + helperRva;
    if (memcmp(fn, kMkvReleaseHelperSig, sizeof(kMkvReleaseHelperSig)) != 0) {
        InterlockedExchange(&g_videoGuardState, 3);
        logmsg("VideoReleaseGuard skipped: unsupported mfmkvsrcsnk.dll build (signature mismatch at RVA 0x8f78)");
        return 0;
    }
    unsigned char patch[12] = { 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0 };
    const uint64_t hook = (uint64_t)(uintptr_t)&Hook_MkvSafeRelease;
    memcpy(patch + 2, &hook, sizeof(hook));
    DWORD old = 0, tmp = 0;
    if (!VirtualProtect(fn, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        InterlockedExchange(&g_videoGuardState, 3);
        logmsg("VideoReleaseGuard skipped: VirtualProtect failed err=%lu", GetLastError());
        return 0;
    }
    memcpy(fn, patch, sizeof(patch));
    VirtualProtect(fn, sizeof(patch), old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), fn, sizeof(patch));
    InterlockedExchange(&g_videoGuardState, 2);
    logmsg("VideoReleaseGuard installed: module=%p rva=0x8f78 hook=%p (guarded mfmkvsrcsnk COM release helper)",
           (void*)mod, (void*)&Hook_MkvSafeRelease);
    return 1;
}

static HRESULT WINAPI Hook_MFCreateSourceReaderFromByteStream(void* pByteStream, void* pAttributes, void** ppSourceReader) {
    if (!g_origMFCreateSourceReaderFromByteStream) return E_FAIL;
    ensureVideoReleaseGuard();
    const HRESULT hr = g_origMFCreateSourceReaderFromByteStream(pByteStream, pAttributes, ppSourceReader);
    ensureVideoReleaseGuard();
    const LONG n = InterlockedIncrement(&g_sourceReaderHookLogs);
    if (n <= 2) {
        logmsg("VideoReleaseGuard: SourceReader create #%ld hr=0x%08lx mkvModule=%p guardState=%ld",
               (long)n, (unsigned long)hr, (void*)GetModuleHandleW(L"mfmkvsrcsnk.dll"),
               (long)InterlockedCompareExchange(&g_videoGuardState, 0, 0));
    }
    return hr;
}

static int patchSourceReaderImport(void) {
    HMODULE hMain = GetModuleHandleA(NULL);
    if (!hMain) return 0;
    unsigned char* base = (unsigned char*)hMain;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return -1;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return -1;
    DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!impRva) return -1;
    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + impRva);
    for (; imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (_stricmp(dll, "MFReadWrite.dll") != 0) continue;
        IMAGE_THUNK_DATA64* orig = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA64* iat = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (int i = 0; orig[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(orig[i].u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + (DWORD)orig[i].u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, "MFCreateSourceReaderFromByteStream") == 0) {
                void* cur = (void*)iat[i].u1.Function;
                if (cur == (void*)&Hook_MFCreateSourceReaderFromByteStream) return 1;
                g_origMFCreateSourceReaderFromByteStream = (PFN_MFCreateSourceReaderFromByteStream)cur;
                DWORD old = 0, tmp = 0;
                if (!VirtualProtect(&iat[i].u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return -1;
                iat[i].u1.Function = (uint64_t)(uintptr_t)&Hook_MFCreateSourceReaderFromByteStream;
                VirtualProtect(&iat[i].u1.Function, sizeof(void*), old, &tmp);
                logmsg("VideoReleaseGuard: MFReadWrite import patched slot=%p orig=%p hook=%p",
                       &iat[i].u1.Function, cur, (void*)&Hook_MFCreateSourceReaderFromByteStream);
                return 1;
            }
        }
        return -1;
    }
    return -1;
}

static bool computeFileSha256(const char* path, char outHex[65]) {
    outHex[0] = 0;
    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    if (CryptAcquireContextA(&hProv, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash)) {
            unsigned char buf[65536];
            bool readOk = true, hashOk = true;
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(hFile, buf, (DWORD)sizeof(buf), &got, NULL)) { readOk = false; break; }
                if (got == 0) break;
                if (!CryptHashData(hHash, buf, got, 0)) { hashOk = false; break; }
            }
            if (readOk && hashOk) {
                BYTE digest[32];
                DWORD dlen = sizeof(digest);
                if (CryptGetHashParam(hHash, HP_HASHVAL, digest, &dlen, 0) && dlen == 32) {
                    for (DWORD i = 0; i < 32; ++i) snprintf(outHex + i * 2, 3, "%02X", digest[i]);
                    outHex[64] = 0;
                    ok = true;
                }
            }
        }
    }
    if (hHash) CryptDestroyHash(hHash);
    if (hProv) CryptReleaseContext(hProv, 0);
    CloseHandle(hFile);
    if (!ok) outHex[0] = 0;
    return ok;
}

static bool verifyGameBuildIdentity(void) {
    char exePath[MAX_PATH] = {0};
    snprintf(exePath, sizeof(exePath), "%sAOT3.exe", g_dirA);
    uint64_t fileSize = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExA(exePath, GetFileExInfoStandard, &fad)) {
        fileSize = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    }
    char hash[65];
    bool hashed = computeFileSha256(exePath, hash);
    bool ok = hashed && isSupportedGameBuild(fileSize, hash);
    logmsg("Game build identity: exe=%s size=%llu sha256=%s supported=%d",
           exePath, (unsigned long long)fileSize, hashed ? hash : "<hash failed>", ok ? 1 : 0);
    return ok;
}

static DWORD WINAPI InitThread(LPVOID) {
    Sleep(20);
    bool buildSupported = verifyGameBuildIdentity();
    if (!buildSupported) {
        g_streamTrace = 0;
        logmsg("Unsupported AOT3.exe build: PoolConfig hook and StreamTrace disabled (generic D3D12 hooks remain)");
    }
    int res = 0;
    for (int i = 0; i < 2000; ++i) {
        res = patchGameImport(0);
        if (res != 0) break;
        Sleep(5);
    }
    if (res == 1) logmsg("init done, D3D12 hook=installed");
    else { patchGameImport(1); logmsg("init FAILED to install D3D12CreateDevice hook (res=%d)", res); }
    if (buildSupported) {
        if (patchPoolConfigCallSite()) logmsg("init done, PoolConfig hook=installed");
        else logmsg("PoolConfig hook NOT installed (continuing without)");
        if (isLodScaleActive(g_lodDistanceScale)) {
            if (patchApplyQualityCallSite()) logmsg("init done, LodDistanceScale hook=installed");
            else logmsg("LodDistanceScale hook NOT installed (continuing with engine default)");
        } else {
            logmsg("LodDistanceScale=%.4f (engine default; hook not installed)", (double)g_lodDistanceScale);
        }
        if (g_workerThreadUnlock) applyWorkerThreadPatches();
        else logmsg("WorkerThreadUnlock=false (engine thread caps unchanged)");
        if (!g_elideEmptyCopySignals) logmsg("ElideEmptyCopySignals=false (command queue hooks unchanged)");
        if (g_uploadBoundsGuard) {
            if (patchUploadBoundsGuardCallSite()) logmsg("init done, UploadBoundsGuard hook=installed");
            else logmsg("UploadBoundsGuard hook NOT installed");
        } else {
            logmsg("UploadBoundsGuard=false (upload copy call site unchanged)");
        }
        if (g_streamingFenceYield) {
            if (patchStreamingFenceYield()) logmsg("init done, StreamingFenceYield hook=installed");
            else logmsg("StreamingFenceYield hook NOT installed");
        } else {
            logmsg("StreamingFenceYield=false (streaming worker loop unchanged)");
        }
        if (patchUploadFenceWaitTiming()) logmsg("init done, UploadFenceWaitTiming hook=installed");
        else logmsg("UploadFenceWaitTiming hook NOT installed (upload fence wait time unavailable)");
        if (g_uploadBatchSubmit) {
            if (patchUploadBatchSubmit()) logmsg("init done, UploadBatchSubmit hook=installed");
            else logmsg("UploadBatchSubmit hook NOT installed");
        } else {
            logmsg("UploadBatchSubmit=false (upload command stream unchanged)");
        }
        if (g_videoReleaseGuard) {
            ensureVideoReleaseGuard();
            if (patchSourceReaderImport()) logmsg("init done, VideoReleaseGuard import hook=installed");
            else logmsg("VideoReleaseGuard import hook NOT installed (mfmkvsrcsnk helper left unchanged)");
        } else {
            logmsg("VideoReleaseGuard=false (mfmkvsrcsnk COM release helper unchanged)");
        }
        if (g_loaderPriorityBoost) startLoaderPriorityBoostThread();
        else logmsg("LoaderPriorityBoost=false (loader priorities and timer unchanged)");
        if (g_telemetry) startTelemetryThread();
        else logmsg("Telemetry=false (periodic 5 s counters disabled)");
    } else {
        logmsg("PoolConfig hook skipped (unsupported AOT3.exe build)");
        if (isLodScaleActive(g_lodDistanceScale)) logmsg("LodDistanceScale hook skipped (unsupported AOT3.exe build)");
        if (g_workerThreadUnlock) logmsg("WorkerThreadUnlock skipped (unsupported AOT3.exe build)");
        if (g_elideEmptyCopySignals) logmsg("ElideEmptyCopySignals skipped (unsupported AOT3.exe build)");
        if (g_uploadBoundsGuard) logmsg("UploadBoundsGuard skipped (unsupported AOT3.exe build)");
        if (g_streamingFenceYield) logmsg("StreamingFenceYield skipped (unsupported AOT3.exe build)");
        logmsg("UploadFenceWaitTiming skipped (unsupported AOT3.exe build)");
        if (g_uploadBatchSubmit) logmsg("UploadBatchSubmit skipped (unsupported AOT3.exe build)");
        if (g_videoReleaseGuard) logmsg("VideoReleaseGuard skipped (unsupported AOT3.exe build)");
        if (g_loaderPriorityBoost) logmsg("LoaderPriorityBoost skipped (unsupported AOT3.exe build)");
        if (g_telemetry) logmsg("Telemetry skipped (unsupported AOT3.exe build)");
    }
    return 0;
}

static void initOnce(void) {
    g_t0 = GetTickCount64();
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_lodLock);
    char pathA[MAX_PATH] = {0};
    GetModuleFileNameA(g_hModule, pathA, MAX_PATH);
    snprintf(g_dirA, sizeof(g_dirA), "%s", pathA);
    char* slash = strrchr(g_dirA, '\\');
    if (slash) *(slash + 1) = 0;
    snprintf(g_logPath, sizeof(g_logPath), "%sAOT3VRAMFix.log", g_dirA);
    g_log = fopen(g_logPath, "a");
    loadConfig();
    const char* poolModeName = g_poolMode == PoolMode::Auto ? "auto" : (g_poolMode == PoolMode::Fixed ? "fixed" : "stock");
    logmsg("==== AOT3VRAMFix (XInput proxy) loaded: dll=%s config=embedded-dll enabled=%d mode=%s minMB=%u maxMB=%u force=%d logRes=%d maxStreamChunks=%d streamTrace=%d poolMode=%s poolInitialUnits=%d poolChunkUnits=%d poolLimitUnits=%d lodDistanceScale=%.3f workerThreadUnlock=%d elideEmptyCopySignals=%d uploadBoundsGuard=%d uploadBatchSubmit=%d videoReleaseGuard=%d streamingFenceYield=%d loaderPriorityBoost=%d telemetry=%d ====",
           pathA, g_enabled, g_mode, g_minHeapMB, g_maxHeapMB, g_forcePriority, g_logResources, g_maxStreamChunks, g_streamTrace, poolModeName, g_poolInitialUnits, g_poolChunkUnits, g_poolLimitUnits, (double)g_lodDistanceScale, g_workerThreadUnlock, g_elideEmptyCopySignals, g_uploadBoundsGuard, g_uploadBatchSubmit, g_videoReleaseGuard, g_streamingFenceYield, g_loaderPriorityBoost, g_telemetry);
    if (g_streamTrace) {
        logmsg("StreamTrace enabled: maxRecords=%u unitBytes=%llu (opt-in research trace; verbose resource logs stay controlled by LogResources)",
               kStreamTraceMaxRecords, (unsigned long long)kStreamTracePoolUnitBytes);
    }
    CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        initOnce();
    }
    return TRUE;
}

// ---- XInput proxy exports ----
// Forward the complete XInput1_4 API to the real system DLL. Only exporting
// ordinals 2 and 3 is not enough: Steam Input, third-party wrappers and some
// controllers also use XInputGetStateEx (ordinal 100), capabilities, battery,
// keystroke and guide-button functions.
typedef struct { WORD wButtons; BYTE bLeftTrigger; BYTE bRightTrigger; SHORT sThumbLX; SHORT sThumbLY; SHORT sThumbRX; SHORT sThumbRY; } XINPUT_GAMEPAD_X;
typedef struct { DWORD dwPacketNumber; XINPUT_GAMEPAD_X Gamepad; } XINPUT_STATE_X;
typedef struct { WORD wLeftMotorSpeed; WORD wRightMotorSpeed; } XINPUT_VIBRATION_X;

typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD, void*);
typedef DWORD (WINAPI *PFN_XInputSetState)(DWORD, void*);
typedef void  (WINAPI *PFN_XInputEnable)(BOOL);
typedef DWORD (WINAPI *PFN_XInputGetCapabilities)(DWORD, DWORD, void*);
typedef DWORD (WINAPI *PFN_XInputGetBatteryInformation)(DWORD, BYTE, void*);
typedef DWORD (WINAPI *PFN_XInputGetKeystroke)(DWORD, DWORD, void*);
typedef DWORD (WINAPI *PFN_XInputGetAudioDeviceIds)(DWORD, LPWSTR, UINT*, LPWSTR, UINT*);
typedef DWORD (WINAPI *PFN_XInputGetStateEx)(DWORD, void*);
typedef DWORD (WINAPI *PFN_XInputWaitForGuideButton)(DWORD, DWORD, void*);
typedef DWORD (WINAPI *PFN_XInputCancelGuideButtonWait)(DWORD);
typedef DWORD (WINAPI *PFN_XInputPowerOffController)(DWORD);
typedef DWORD (WINAPI *PFN_XInputGetBaseBusInformation)(DWORD, void*);

static PFN_XInputGetState g_xinputGetState = NULL;
static PFN_XInputSetState g_xinputSetState = NULL;
static PFN_XInputEnable g_xinputEnable = NULL;
static PFN_XInputGetCapabilities g_xinputGetCapabilities = NULL;
static PFN_XInputGetBatteryInformation g_xinputGetBatteryInformation = NULL;
static PFN_XInputGetKeystroke g_xinputGetKeystroke = NULL;
static PFN_XInputGetAudioDeviceIds g_xinputGetAudioDeviceIds = NULL;
static PFN_XInputGetStateEx g_xinputGetStateEx = NULL;
static PFN_XInputWaitForGuideButton g_xinputWaitForGuideButton = NULL;
static PFN_XInputCancelGuideButtonWait g_xinputCancelGuideButtonWait = NULL;
static PFN_XInputPowerOffController g_xinputPowerOffController = NULL;
static PFN_XInputGetBaseBusInformation g_xinputGetBaseBusInformation = NULL;
static volatile LONG g_xinputInit = 0;

static void ensureXInput(void) {
    if (InterlockedCompareExchange(&g_xinputInit, 1, 0) == 0) {
        WCHAR path[MAX_PATH];
        path[0] = 0;
        UINT len = GetSystemDirectoryW(path, MAX_PATH);
        if (len > 0 && len < MAX_PATH - 14) lstrcatW(path, L"\\XInput1_4.dll");
        HMODULE h = path[0] ? LoadLibraryW(path) : NULL;
        if (h) {
            g_xinputGetState = (PFN_XInputGetState)GetProcAddress(h, "XInputGetState");
            g_xinputSetState = (PFN_XInputSetState)GetProcAddress(h, "XInputSetState");
            g_xinputEnable = (PFN_XInputEnable)GetProcAddress(h, "XInputEnable");
            g_xinputGetCapabilities = (PFN_XInputGetCapabilities)GetProcAddress(h, "XInputGetCapabilities");
            g_xinputGetBatteryInformation = (PFN_XInputGetBatteryInformation)GetProcAddress(h, "XInputGetBatteryInformation");
            g_xinputGetKeystroke = (PFN_XInputGetKeystroke)GetProcAddress(h, "XInputGetKeystroke");
            g_xinputGetAudioDeviceIds = (PFN_XInputGetAudioDeviceIds)GetProcAddress(h, "XInputGetAudioDeviceIds");
            g_xinputGetStateEx = (PFN_XInputGetStateEx)GetProcAddress(h, (LPCSTR)MAKEINTRESOURCEA(100));
            g_xinputWaitForGuideButton = (PFN_XInputWaitForGuideButton)GetProcAddress(h, (LPCSTR)MAKEINTRESOURCEA(101));
            g_xinputCancelGuideButtonWait = (PFN_XInputCancelGuideButtonWait)GetProcAddress(h, (LPCSTR)MAKEINTRESOURCEA(102));
            g_xinputPowerOffController = (PFN_XInputPowerOffController)GetProcAddress(h, (LPCSTR)MAKEINTRESOURCEA(103));
            g_xinputGetBaseBusInformation = (PFN_XInputGetBaseBusInformation)GetProcAddress(h, (LPCSTR)MAKEINTRESOURCEA(104));
        }
        InterlockedExchange(&g_xinputInit, 2);
    } else {
        while (InterlockedCompareExchange(&g_xinputInit, 2, 2) != 2) Sleep(0);
    }
}

extern "C" DWORD WINAPI XInputGetState(DWORD dwUserIndex, XINPUT_STATE_X* pState) {
    ensureXInput();
    return g_xinputGetState ? g_xinputGetState(dwUserIndex, pState) : 1167;
}

extern "C" DWORD WINAPI XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION_X* pVibration) {
    ensureXInput();
    return g_xinputSetState ? g_xinputSetState(dwUserIndex, pVibration) : 1167;
}

extern "C" void WINAPI XInputEnable(BOOL enable) {
    ensureXInput();
    if (g_xinputEnable) g_xinputEnable(enable);
}

extern "C" DWORD WINAPI XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities) {
    ensureXInput();
    return g_xinputGetCapabilities ? g_xinputGetCapabilities(dwUserIndex, dwFlags, pCapabilities) : 1167;
}

extern "C" DWORD WINAPI XInputGetBatteryInformation(DWORD dwUserIndex, BYTE devType, void* pBatteryInformation) {
    ensureXInput();
    return g_xinputGetBatteryInformation ? g_xinputGetBatteryInformation(dwUserIndex, devType, pBatteryInformation) : 1167;
}

extern "C" DWORD WINAPI XInputGetKeystroke(DWORD dwUserIndex, DWORD dwReserved, void* pKeystroke) {
    ensureXInput();
    return g_xinputGetKeystroke ? g_xinputGetKeystroke(dwUserIndex, dwReserved, pKeystroke) : 1167;
}

extern "C" DWORD WINAPI XInputGetAudioDeviceIds(DWORD dwUserIndex, LPWSTR pRenderDeviceId, UINT* pRenderCount, LPWSTR pCaptureDeviceId, UINT* pCaptureCount) {
    ensureXInput();
    return g_xinputGetAudioDeviceIds ? g_xinputGetAudioDeviceIds(dwUserIndex, pRenderDeviceId, pRenderCount, pCaptureDeviceId, pCaptureCount) : 1167;
}

extern "C" DWORD WINAPI XInputGetStateEx(DWORD dwUserIndex, XINPUT_STATE_X* pState) {
    ensureXInput();
    return g_xinputGetStateEx ? g_xinputGetStateEx(dwUserIndex, pState) : 1167;
}

extern "C" DWORD WINAPI XInputWaitForGuideButton(DWORD dwUserIndex, DWORD dwFlag, void* pVoid) {
    ensureXInput();
    return g_xinputWaitForGuideButton ? g_xinputWaitForGuideButton(dwUserIndex, dwFlag, pVoid) : 1167;
}

extern "C" DWORD WINAPI XInputCancelGuideButtonWait(DWORD dwUserIndex) {
    ensureXInput();
    return g_xinputCancelGuideButtonWait ? g_xinputCancelGuideButtonWait(dwUserIndex) : 1167;
}

extern "C" DWORD WINAPI XInputPowerOffController(DWORD dwUserIndex) {
    ensureXInput();
    return g_xinputPowerOffController ? g_xinputPowerOffController(dwUserIndex) : 1167;
}

extern "C" DWORD WINAPI XInputGetBaseBusInformation(DWORD dwUserIndex, void* pBusInformation) {
    ensureXInput();
    return g_xinputGetBaseBusInformation ? g_xinputGetBaseBusInformation(dwUserIndex, pBusInformation) : 1167;
}
