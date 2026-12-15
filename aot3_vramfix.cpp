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
// Reversible: delete XINPUT1_4.dll (and AOT3VRAMFix.ini) from the game folder.
//
// Build (MinGW-w64 x86_64):
//   g++ -shared -O2 -std=c++17 -static-libgcc -static-libstdc++ -o XINPUT1_4.dll aot3_vramfix.cpp XINPUT1_4.def

#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "pool_policy.h"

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
static char g_iniPath[MAX_PATH] = {0};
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
static int g_logResources = 1;
static int g_forcePriority = 0;
static int g_maxStreamChunks = -1;   // -1 = unlimited; N = max 251MiB streaming expansion heaps allowed
static int g_streamChunksCreated = 0;
static PoolMode g_poolMode = PoolMode::Fixed; // legacy default when PoolMode is missing
static int g_poolInitialUnits = 0;      // 0 = keep original
static int g_poolChunkUnits = 0;
static int g_poolLimitUnits = 0;
static GpuBudgetObservation g_gpuBudget = { false, 0, 0 };
static void* g_poolRelay = NULL;
typedef void (__stdcall *PFN_PoolConfig)(void* src, void* out);
static PFN_PoolConfig g_origPoolConfig = NULL;

typedef HRESULT (__stdcall *PFN_D3D12CreateDevice)(void* pAdapter, uint32_t MinimumFeatureLevel, const GUID_X* riid, void** ppDevice);
typedef HRESULT (__stdcall *PFN_CreateHeap)(void* This, const D3D12_HEAP_DESC_X* pDesc, const GUID_X* riid, void** ppvHeap);
typedef HRESULT (__stdcall *PFN_CreateCommittedResource)(void* This, const D3D12_HEAP_PROPERTIES_X* pHeapProperties, uint32_t HeapFlags, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t InitialResourceState, const void* pOptimizedClearValue, const GUID_X* riidResource, void** ppvResource);
typedef HRESULT (__stdcall *PFN_CreatePlacedResource)(void* This, void* pHeap, uint64_t HeapOffset, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t InitialResourceState, const void* pOptimizedClearValue, const GUID_X* riid, void** ppvResource);
typedef HRESULT (__stdcall *PFN_SetResidencyPriority)(void* This, uint32_t NumObjects, void* const* ppObjects, const uint32_t* pPriorities);
typedef HRESULT (__stdcall *PFN_MakeResident)(void* This, uint32_t NumObjects, void* const* ppObjects);
typedef HRESULT (__stdcall *PFN_Evict)(void* This, uint32_t NumObjects, void* const* ppObjects);

static PFN_D3D12CreateDevice g_origCreateDevice = NULL;
static PFN_CreateHeap g_origCreateHeap = NULL;
static PFN_CreateCommittedResource g_origCreateCommittedResource = NULL;
static PFN_CreatePlacedResource g_origCreatePlacedResource = NULL;
static PFN_SetResidencyPriority g_origSetResidencyPriority = NULL;
static PFN_MakeResident g_origMakeResident = NULL;
static PFN_Evict g_origEvict = NULL;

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
};
static ObjRec g_objs[OBJ_MAX];
static int g_objHash[OBJ_HASH_SIZE];
static int g_objCount = 0;

static unsigned hashPtr(void* p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 17; x *= 0x9E3779B97F4A7C15ull; x ^= x >> 32;
    return (unsigned)(x & (OBJ_HASH_SIZE - 1));
}

// call with g_lock held
static void objPut(void* ptr, uint64_t size, uint32_t kind, uint32_t type, uint32_t flags, uint32_t fmt, uint32_t w, uint32_t h) {
    if (!ptr) return;
    unsigned s = hashPtr(ptr);
    for (int probe = 0; probe < 64; ++probe) {
        int idx = g_objHash[(s + probe) & (OBJ_HASH_SIZE - 1)];
        if (idx == 0) {
            if (g_objCount >= OBJ_MAX) return;
            int ni = ++g_objCount; // 1-based
            ObjRec* r = &g_objs[ni - 1];
            r->ptr = ptr; r->size = size; r->kind = kind; r->type = type; r->flags = flags; r->fmt = fmt; r->w = w; r->h = h;
            g_objHash[(s + probe) & (OBJ_HASH_SIZE - 1)] = ni;
            return;
        }
        ObjRec* r = &g_objs[idx - 1];
        if (r->ptr == ptr) {
            r->size = size; r->kind = kind; r->type = type; r->flags = flags; r->fmt = fmt; r->w = w; r->h = h;
            return;
        }
    }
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
    if (g_logSetPriority) fmtObjList("MakeResident", NumObjects, ppObjects);
    HRESULT hr = g_origMakeResident ? g_origMakeResident(This, NumObjects, ppObjects) : E_FAIL;
    if (g_logSetPriority) logmsg("  -> hr=0x%08x", (unsigned)hr);
    return hr;
}

static HRESULT __stdcall Hook_Evict(void* This, uint32_t NumObjects, void* const* ppObjects) {
    if (g_logSetPriority) fmtObjList("Evict", NumObjects, ppObjects);
    HRESULT hr = g_origEvict ? g_origEvict(This, NumObjects, ppObjects) : E_FAIL;
    if (g_logSetPriority) logmsg("  -> hr=0x%08x", (unsigned)hr);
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
    EnterCriticalSection(&g_lock);
    idx = ++g_createHeapCalls;
    if (SUCCEEDED(hr) && ppvHeap && *ppvHeap && pDesc) {
        objPut(*ppvHeap, pDesc->SizeInBytes, 1, (uint32_t)pDesc->Properties.Type, pDesc->Flags, 0, 0, 0);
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
    return hr;
}

static HRESULT __stdcall Hook_CreateCommittedResource(void* This, const D3D12_HEAP_PROPERTIES_X* hp, uint32_t heapFlags, const D3D12_RESOURCE_DESC_X* pDesc, uint32_t state, const void* clear, const GUID_X* riid, void** ppv) {
    HRESULT hr = g_origCreateCommittedResource ? g_origCreateCommittedResource(This, hp, heapFlags, pDesc, state, clear, riid, ppv) : E_FAIL;
    uint64_t est = estimateResourceBytes(pDesc);
    int idx = 0;
    if (SUCCEEDED(hr) && ppv && *ppv && pDesc) {
        EnterCriticalSection(&g_lock);
        idx = ++g_committedCalls;
        objPut(*ppv, est, 2, pDesc->Dimension, hp ? hp->Type : 0, pDesc->Format, (uint32_t)pDesc->Width, pDesc->Height);
        LeaveCriticalSection(&g_lock);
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
    if (SUCCEEDED(hr) && ppv && *ppv && pDesc) {
        EnterCriticalSection(&g_lock);
        int idx = ++g_placedCalls;
        ObjRec* h = objFind(pHeap);
        if (h) { heapSize = h->size; heapFlags = h->flags; }
        objPut(*ppv, est, 3, pDesc->Dimension, pHeap ? 1 : 0, pDesc->Format, (uint32_t)pDesc->Width, pDesc->Height);
        LeaveCriticalSection(&g_lock);
        if (g_logResources) {
            logmsg("CreatePlacedResource #%d heap=%p(heapSize=%.3fMB heapFlags=0x%x)+0x%llx %s %s(%u) %llux%ux%u mips=%u flags=0x%x approx=%.3fMB ptr=%p -> hr=0x%08x",
                   idx, pHeap, heapSize / 1048576.0, heapFlags, (unsigned long long)HeapOffset,
                   dimName(pDesc->Dimension), fmtName(pDesc->Format), pDesc->Format,
                   (unsigned long long)pDesc->Width, pDesc->Height, pDesc->DepthOrArraySize, pDesc->MipLevels, pDesc->Flags,
                   est / 1048576.0, *ppv, (unsigned)hr);
        }
    }
    return hr;
}

static void patchDeviceVtable(void* iface) {
    if (!iface) return;
    void** vt = *(void***)iface;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_patchedVtableCount; ++i) {
        if (g_patchedVtables[i] == vt) { LeaveCriticalSection(&g_lock); return; }
    }
    DWORD old = 0;
    if (VirtualProtect(&vt[27], sizeof(void*) * 20, PAGE_READWRITE, &old)) { // slots 27..46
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
        DWORD tmp = 0; VirtualProtect(&vt[27], sizeof(void*) * 20, old, &tmp);
        if (g_patchedVtableCount < 16) g_patchedVtables[g_patchedVtableCount++] = vt;
        logmsg("vtable patched at %p (Comm=%p Heap=%p Placed=%p MakeRes=%p Evict=%p SetPrio=%p)",
               vt, (void*)g_origCreateCommittedResource, (void*)g_origCreateHeap, (void*)g_origCreatePlacedResource, (void*)g_origMakeResident, (void*)g_origEvict, (void*)g_origSetResidencyPriority);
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

// ---- Init ----
static void loadConfig(void) {
    g_enabled = GetPrivateProfileIntA("General", "Enabled", 1, g_iniPath);
    GetPrivateProfileStringA("General", "Mode", "log", g_mode, sizeof(g_mode), g_iniPath);
    char pbuf[32] = "high";
    GetPrivateProfileStringA("General", "Priority", "high", pbuf, sizeof(pbuf), g_iniPath);
    g_prioHigh = prioFromName(pbuf);
    g_minHeapMB = (uint32_t)GetPrivateProfileIntA("General", "MinHeapMB", 192, g_iniPath);
    g_maxHeapMB = (uint32_t)GetPrivateProfileIntA("General", "MaxHeapMB", 65536, g_iniPath);
    g_logSetPriority = GetPrivateProfileIntA("General", "LogSetPriority", 1, g_iniPath);
    g_logCreate = GetPrivateProfileIntA("General", "LogCreate", 1, g_iniPath);
    g_logResources = GetPrivateProfileIntA("General", "LogResources", 1, g_iniPath);
    g_logFlush = GetPrivateProfileIntA("General", "LogFlush", 1, g_iniPath);
    g_forcePriority = GetPrivateProfileIntA("General", "ForcePriority", 0, g_iniPath);
    g_maxStreamChunks = GetPrivateProfileIntA("General", "MaxStreamChunks", -1, g_iniPath);
    char modeRaw[32] = {0};
    GetPrivateProfileStringA("General", "PoolMode", "__missing__", modeRaw, sizeof(modeRaw), g_iniPath);
    bool modePresent = strcmp(modeRaw, "__missing__") != 0;
    g_poolMode = parsePoolMode(modePresent ? modeRaw : nullptr, modePresent);
    g_poolInitialUnits = GetPrivateProfileIntA("General", "PoolInitialUnits", 0, g_iniPath);
    g_poolChunkUnits = GetPrivateProfileIntA("General", "PoolChunkUnits", 0, g_iniPath);
    g_poolLimitUnits = GetPrivateProfileIntA("General", "PoolLimitUnits", 0, g_iniPath);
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

static DWORD WINAPI InitThread(LPVOID) {
    Sleep(20);
    int res = 0;
    for (int i = 0; i < 2000; ++i) {
        res = patchGameImport(0);
        if (res != 0) break;
        Sleep(5);
    }
    if (res == 1) logmsg("init done, D3D12 hook=installed");
    else { patchGameImport(1); logmsg("init FAILED to install D3D12CreateDevice hook (res=%d)", res); }
    if (patchPoolConfigCallSite()) logmsg("init done, PoolConfig hook=installed");
    else logmsg("PoolConfig hook NOT installed (continuing without)");
    return 0;
}

static void initOnce(void) {
    g_t0 = GetTickCount64();
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_logLock);
    char pathA[MAX_PATH] = {0};
    GetModuleFileNameA(g_hModule, pathA, MAX_PATH);
    snprintf(g_dirA, sizeof(g_dirA), "%s", pathA);
    char* slash = strrchr(g_dirA, '\\');
    if (slash) *(slash + 1) = 0;
    snprintf(g_iniPath, sizeof(g_iniPath), "%sAOT3VRAMFix.ini", g_dirA);
    snprintf(g_logPath, sizeof(g_logPath), "%sAOT3VRAMFix.log", g_dirA);
    g_log = fopen(g_logPath, "a");
    loadConfig();
    const char* poolModeName = g_poolMode == PoolMode::Auto ? "auto" : (g_poolMode == PoolMode::Fixed ? "fixed" : "stock");
    logmsg("==== AOT3VRAMFix (XInput proxy) loaded: dll=%s ini=%s enabled=%d mode=%s minMB=%u maxMB=%u force=%d logRes=%d maxStreamChunks=%d poolMode=%s poolInitialUnits=%d poolChunkUnits=%d poolLimitUnits=%d ====",
           pathA, g_iniPath, g_enabled, g_mode, g_minHeapMB, g_maxHeapMB, g_forcePriority, g_logResources, g_maxStreamChunks, poolModeName, g_poolInitialUnits, g_poolChunkUnits, g_poolLimitUnits);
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
