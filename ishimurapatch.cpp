// ============================================================================
//  Ishimura Patch  (ishimurapatch.asi)  -  Dead Space (2023)
// ----------------------------------------------------------------------------
//  It times the game's D3D12 GPU memory requests and the residency waits
//  inside them, and logs the frames they slow down. 0.2.0 adds the first fix,
//  SUBALLOCATION (off by default, F9 switches it live): the game's small
//  committed resources are created as placed resources inside a few large
//  pre-made heaps instead.
//
//  Why: at streaming boundaries (the lift test spot) the game creates
//  hundreds of small GPU resources in one frame. D3D12 makes each one
//  resident at creation and blocks the creating thread on the paging fence
//  (D3D12Core!CDevice::MakeResident_Worker -> PerNodePagingOperation::Wait),
//  about 0.3 ms of frame per request (ETW trace, 10/18). This build splits
//  that cost into the request and the wait, per thread and per frame, before
//  any fix is attempted.
//
//  What is hooked (none of it is game code; Dead Space.exe is Denuvo-
//  protected and stays untouched):
//   - d3d12.dll!D3D12CreateDevice (MinHook), to find the device.
//   - The device's vtable: every Create*Resource / CreateHeap* variant,
//     MakeResident, Evict, EnqueueMakeResident. Slots come from vtindex.c.
//   - Present / Present1 (MinHook, on the code), the frame boundary, found
//     through a throwaway 8x8 swap chain on a hidden window.
//   - D3DKMTWaitForSynchronizationObjectFromCpu (MinHook), the kernel wait
//     the residency fence goes through.
//
//  Suballocation: in-game (0.1.1, lift pass) the worst frame was 98.8 ms,
//  447 committed creates at ~0.2 ms each (60% of it the residency wait) on
//  one job thread, next to 438 placed creates at ~0.01 ms each. Over a
//  session the game made 20,622 committed creates (6.8 s of thread time),
//  nearly all DEFAULT-heap, CREATE_NOT_ZEROED, flags 0 or UAV, <= 4 MB. Only
//  that shape is redirected: NOT_ZEROED means reused memory is acceptable,
//  and no render targets or depth buffers means no placed-resource
//  initialization rules apply. A resource's pages go back to the pool when
//  D3D12 destroys it (a tracker set with SetPrivateDataInterface is released
//  then). Anything that fails falls back to the committed path.
//  0.2.1, from the 0.2.0 A/B: with the fix on, the creates left committed
//  were textures over 4 MB (~1 ms each, 389 ms a minute) and 64 KB READBACK
//  buffers in batches of ~50 (15-17 ms frames). The size cap is now 16 MB,
//  UPLOAD and READBACK buffers get their own pools, and blocks are made
//  ahead of need on a background thread instead of mid-burst.
//
//  Logging (ishimurapatch.ini), ordered by detail as in Mouse Fix: 1 = what
//  was hooked and any errors, then quiet. 2 = also a HITCH line per slow
//  frame, a STATS line every 30 s, the queues, pool growth, the player's keys
//  and live ini changes (Log2). 3 = also every request and every frame,
//  written by a background thread from a lock-free ring so the hooks never
//  touch the file; the capture key saves the last minute to its own file.
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include <time.h>
#include <math.h>
#include <algorithm>
#include <mmsystem.h>
#include <shlobj.h>
#include "third_party/minhook/include/MinHook.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "advapi32.lib")   // RegGetValue, for the SYSTEM line
#pragma comment(lib, "winmm.lib")   // PlaySound, for the toggle chime
#pragma comment(lib, "shell32.lib")   // SHGetFolderPath, for the pool test's desktop folder

// The version only changes when a version is released. Which build this is
// - the commit it was built from, uncommitted changes, when - comes from
// build.bat (build_id.h) and the compiler, so every log names its exact build.
static const char* MOD_VERSION = "0.3.12";
#if __has_include("build_id.h")
#include "build_id.h"
#else
#define BUILD_ID "unknown"
#endif
static const char* BUILD_STAMP = BUILD_ID ", " __DATE__ " " __TIME__;

extern "C" {
extern const int VT_GetResourceAllocationInfo, VT_CreateCommittedResource, VT_CreateHeap,
    VT_CreatePlacedResource, VT_CreateReservedResource, VT_MakeResident, VT_Evict, VT_GetDeviceRemovedReason,
    VT_EnqueueMakeResident, VT_SetResidencyPriority, VT_CreateCommittedResource1, VT_CreateHeap1, VT_CreateReservedResource1,
    VT_CreateCommittedResource2, VT_CreatePlacedResource1, VT_CreateCommittedResource3,
    VT_CreatePlacedResource2, VT_CreateReservedResource2, VT_Present, VT_Present1,
    VT_CreateCommandQueue, VT_CreateCommandQueue1, VT_Q_ExecuteCommandLists, VT_Q_Signal, VT_Q_Wait,
    VT_CreateGraphicsPipelineState, VT_CreateComputePipelineState, VT_CreateCommandAllocator,
    VT_CreatePipelineLibrary, VT_CreatePipelineState;
}

// ----------------------------------------------------------------------------
// Files and config
// ----------------------------------------------------------------------------
struct Files
{
    HMODULE module = NULL;
    char    iniPath[MAX_PATH] = {};
    char    logPath[MAX_PATH] = {};
    char    marksPath[MAX_PATH] = {};
    char    memPath[MAX_PATH] = {};   // ishimurapatch_memory.txt: the texture pool's remembered low
    SYSTEMTIME started = {};   // when the mod loaded, for the marks file's session header
    bool    iniCreated = false;
};
static Files g_files;
static bool g_wineMode = false;

// Proton/Wine exports wine_get_version from ntdll; vkd3d-proton does its own
// resource suballocation, so the extra heaps only cause freezes there.
static bool DetectWine()
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    return nt && GetProcAddress(nt, "wine_get_version") != NULL;
}

struct Config
{
    int  logging = 2;
    int  hitchMs = 20;
    char captureKey[32] = "F8";
    int  suballocate = 1;
    char toggleKey[32] = "F9";
    int  blockMB = 128;
    int  prewarmBlocks = 4;
    int  maxResourceKB = 16384;
    int  maxPoolMB = 4096;
    int  hostBlockMB = 32;
    int  maxHostPoolMB = 512;
    int  probe = 0;
    int  reflex = 0;
    int  dataReadMBs = 0;
    int  maxFps = 0;
    int  raiseDirectQueue = 0;
    int  subGpuTextures   = 0;
    int  raiseCopyQueue = 1;
    int  crashInfo = 1;
    int  fakeVramMB = 0;   // [Advanced] FakeVramMB: testing - leave the game about this much of the card (FillVram)
    int  debugLayer = 0;   // [Advanced] DebugLayer: testing - D3D12's debug layer on, its messages in the log
    struct { char cls[96], fld[96], val[64]; bool cap; } engine[16];   // [Engine] Class.Field = value (cap: only ever lowered)
    int  nEngine = 0;
    int  autoPool = 1;     // the texture pool cap (AutoPoolWanted); a test run's Engine = 0 switches it off
};
static Config g_cfg;

// The test mode (see PoolTestStart): ishimurapatch_test.txt lists the runs,
// one per launch; this launch's run, and its settings that aren't ini keys.
struct TestRun
{
    char name[128] = "";
    bool def = true, host = true;   // PoolGpu, PoolCpu: the GPU pool (DEFAULT); the CPU-visible ones (UPLOAD, READBACK)
    int  kinds = 3;                 // PoolKinds: into the GPU pool: 1 buffers, 2 textures, 3 both
    bool noUav = false;             // PoolNoUav: no buffers the GPU writes itself (UAV) in the GPU pool
    int  heapOnly = 0;              // PoolHeapOnly: the GPU pool's heaps flagged for one kind: 1 buffers, 2 textures
    bool skipResidency = false;     // SkipResidency: the game's MakeResident / Evict calls leave pooled resources out
    bool zeroed = false;            // ZeroedHeaps: heaps made without CREATE_NOT_ZEROED
    bool noPrewarm = false;         // NoPrewarm: no blocks made when the device appears: only once the game asks
    bool noGrower = false;          // NoGrower: no blocks made ahead of need: only when a pool runs dry
    int  seconds = 0;               // Seconds: this launch's length (0: [Test] Seconds)
    int  afterMark = 0;             // AfterMark: end this many seconds after the player's latest mark; Seconds only applies until the first
    int  squeezeMB = 0, squeezeAt = 0;   // SqueezeMB, SqueezeAt: take this much graphics memory this many seconds in
};
struct PoolTest
{
    int           count = 0, seconds = 300;   // the runs in the file; how long a launch without a crash runs
    int           n = 0, tries = 0;   // this launch's run (1-based) and its attempt
    TestRun       run;
    const TestRun* v = NULL;          // null: no test this launch
    char          state[MAX_PATH] = {}, out[MAX_PATH] = {};   // the test file; the desktop folder (with its slash)
    volatile LONG ended = 0, residencyPooled = 0;
    volatile LONGLONG lastMark = 0;   // when the player last pressed the mark key (0: not yet)
};
static PoolTest g_pt;
static void PoolTestStart(const char* gameDir);
static DWORD WINAPI PoolTestTimer(LPVOID);

// Test builds (build.bat test, TEST_BUILD) go to playtesters: the ini is five
// keys with neutral names in one [Settings] section (everything else keeps
// its default), the engine setting is one switch, StreamingFix, whose field
// name is kept out of the binary's plain text, and the log says neutral words
// (Neutral(), below; the word list is in context/test-build-words.md).
#ifdef TEST_BUILD
#define INI_FIX "Settings"
#define INI_ADV "Settings"
#define KEY_SUBALLOCATE "MemoryFix"
#define BUILD_KIND " test build"
#else
#define INI_FIX "Fix"
#define INI_ADV "Advanced"
#define KEY_SUBALLOCATE "Suballocate"
#define BUILD_KIND ""
#endif

#ifdef TEST_BUILD
template <size_t N> struct Hidden
{
    char b[N];
    constexpr Hidden(const char (&s)[N]) : b{} { for (size_t i = 0; i < N; ++i) b[i] = (char)(s[i] ^ (0x5A + 7 * i)); }
    void Get(char* out) const { for (size_t i = 0; i < N; ++i) out[i] = (char)(b[i] ^ (0x5A + 7 * i)); }
};
static constexpr Hidden<sizeof("ForceLoadStreamingImmediate")> STREAMING_FLD("ForceLoadStreamingImmediate");
static const char* STREAMING_CLS = "TextureStreamingSettings";   // in the binary anyway (frostbite.h SHAPES)

static const char* DEFAULT_INI =
"[Settings]\n"
"MemoryFix = 1\n"
"StreamingFix = 1\n"
"ToggleKey = F9\n"
"CaptureKey = F8\n"
"Logging = 2\n";
#else
static const char* DEFAULT_INI =
"; ============================================================================\n"
";  Dead Space (2023) Ishimura Patch - configuration\n"
";\n"
";  Fixes the traversal stutter at streaming boundaries (walking off a lift,\n"
";  through doors, down hallways). Nothing on disk is changed.\n"
";\n"
";  Every setting here is optional. If you run into problems, delete this\n"
";  file and it will be recreated with defaults on the next launch.\n"
";\n"
";  Edit with any text editor. Changes take effect within about a second\n"
";  of saving - even while the game is running - except the settings marked\n"
";  (read at launch). Check ishimurapatch.log (same folder) to confirm what\n"
";  was applied.\n"
"; ============================================================================\n"
"\n"
"; ============================================================================\n"
";  FIXES\n"
"; ============================================================================\n"
"\n"
"[Fix]\n"
"\n"
"; Most of the stutter comes from the game asking Windows for hundreds of\n"
"; small GPU memory blocks in one frame, each one a slow round trip. With\n"
"; this on, those small textures and buffers are carved out of a few large\n"
"; blocks made in advance instead. (Lift test: worst frame ~106 -> ~18 ms.)\n"
"; Switching it applies to textures made from then on.\n"
"; 1 = fixed (default), 0 = stock game behavior\n"
"Suballocate = 1\n"
"\n"
"; Press this key while playing to switch Suballocate on or off, for\n"
"; comparing the two in one session. A rising chime means on, a falling one\n"
"; off, and the new value is saved to Suballocate above. F1-F12, a\n"
"; letter, or Mouse4 / Mouse5 (the mouse's side buttons); empty = off.\n"
"ToggleKey = F9\n"
"\n"
"; (read at launch) At a streaming boundary the game's copy queue uploads\n"
"; the new area's data while the graphics queue waits for those uploads.\n"
"; This creates the copy queue at high priority so they finish sooner.\n"
"; (Lift test: about 25% fewer uneven frames.)\n"
"; 1 = on (default), 0 = the game's normal priority\n"
"RaiseCopyQueue = 1\n"
"\n"
"; (read at launch) The large blocks in graphics memory: their size (MB,\n"
"; 16-256), how many are made when the game starts (0-16; more are added\n"
"; in the background before they're needed), and the most they may total\n"
"; (MB, 256-16384). At that limit, further requests are left as the game\n"
"; made them, so this caps the extra graphics memory the fix can hold.\n"
"BlockMB = 128\n"
"PrewarmBlocks = 4\n"
"MaxPoolMB = 4096\n"
"\n"
"; (read at launch) The largest single resource carved out of a block (KB,\n"
"; 64-16384; never more than half a block). Larger ones stay as the game\n"
"; made them.\n"
"MaxResourceKB = 16384\n"
"\n"
"; (read at launch) The same for the small buffers the CPU and GPU pass\n"
"; data through (system memory, not graphics memory): block size (MB,\n"
"; 4-64) and the most they may total (MB, 16-2048).\n"
"HostBlockMB = 32\n"
"MaxHostPoolMB = 512\n"
"\n"
"\n"
"[Reflex]\n"
"\n"
"; (read at launch) NVIDIA Reflex, which the game runs with no menu option.\n"
"; It paces each frame to keep the queue of finished frames empty, so every\n"
"; small hitch reaches the screen; without it, most of the frames left over\n"
"; from a streaming boundary don't (lift test: half as many long frames on\n"
"; screen, for about 0.5 ms more latency at a 163 fps cap). 0 keeps NVIDIA's\n"
"; Reflex plugin (sl.reflex.dll) from loading; the file is not touched.\n"
"; 0 = off (default), 1 = the game's choice\n"
"Reflex = 0\n"
"\n"
"\n"
"; ============================================================================\n"
";  ENGINE SETTINGS - the game's own options, set in the running game\n"
"; ============================================================================\n"
"\n"
"[Engine]\n"
"\n"
"; Written into the running game a few seconds after it starts, and kept\n"
"; that way (logged). One per line, as Class.Field = value. Delete a line,\n"
"; or put ; in front of it, and the game's own value is put back.\n"
";\n"
"; ForceLoadStreamingImmediate: the game normally stops a frame to finish\n"
"; loading a texture it needs right now. Off, the frame goes on with a\n"
"; slightly lower-detail version for a few frames until the sharp one is\n"
"; in. With [Fix] on this takes the lift test's worst frame ~18 -> ~12 ms.\n"
"TextureStreamingSettings.ForceLoadStreamingImmediate = 0\n"
";\n"
"; PoolSize: the game's texture pool, sized from the card it detects. With\n"
"; [Fix] on, the mod lowers it on cards with less than about 8 GB, so the\n"
"; game doesn't slow to a crawl at the memory limit (logged as TEXTURE POOL).\n"
"; A PoolSize line here replaces that with your own value.\n"
"; TextureStreamingSettings.PoolSize = 1800000\n"
"\n"
"\n"
"[Advanced]\n"
"\n"
"; Write a log to ishimurapatch.log (a fresh file every launch). At 128 MB\n"
"; it becomes ishimurapatch.previous.log and a new one starts, so a long\n"
"; session keeps the latest 128-256 MB.\n"
";  0 = off\n"
";  1 = what was hooked and any errors, then nothing more\n"
";  2 = (default) also one HITCH line for every frame at least HitchMs\n"
";      long, a STATS line every 30 seconds, and the mark key's MARK lines.\n"
";      About 1 MB an hour; fine for long sessions.\n"
";  3 = everything (read at launch): also every GPU memory request and\n"
";      every frame, stamped in ms since the game started. Roughly 10-15 MB\n"
";      a minute; turn it on to reproduce a problem, then send the log.\n"
"Logging = 2\n"
"\n"
"; A frame at least this long (ms) gets a HITCH line (Logging 2 and 3).\n"
"HitchMs = 20\n"
"\n"
"; Press this key right after a stutter or anything odd (Logging 2 and 3):\n"
"; a short beep, a numbered line with the time in ishimurapatch_marks.txt\n"
"; for you to write what happened after it (the file is added to, never\n"
"; replaced), and a matching MARK line in the log. At Logging = 3 the last\n"
"; minute of the log is also saved to its own file,\n"
"; ishimurapatch_capture_<date>_<time>.log. F1-F12, a letter, or Mouse4 /\n"
"; Mouse5 (the mouse's side buttons); empty = off.\n"
"CaptureKey = F8\n"
"\n"
"; (read at launch) If the game crashes with a GPU error (its \"DirectX\n"
"; error\" box), save a report for a bug report to\n"
"; ishimurapatch_crash_<date>_<time>.log. A relaunch doesn't overwrite it;\n"
"; the newest 10 are kept.\n"
";  0 = off: no crash reports\n"
";  1 = on (default): the reason, the mod's memory state, the last 30\n"
";      seconds of frames and the end of the log. Costs nothing while you play.\n"
";  2 = also, for a bad memory access, the address and what was there\n"
";      (Windows' DRED). A very small GPU cost.\n"
";  3 = also every GPU command, so the report shows what the GPU was doing\n"
";      when it failed. About 2% of GPU time; for chasing a crash.\n"
"CrashInfo = 1\n"
"\n"
"\n"
"; DEVELOPMENT (live). Cap how fast the game reads its own data archives,\n"
"; in MB/s. At a streaming boundary the engine decompresses the new area\n"
"; on the same worker threads the frame needs; capping the reads makes the\n"
"; chunks arrive over more frames, so that work is spread out too. This is\n"
"; what installing the game on a slow drive does, applied after the drive,\n"
"; so only the game's own archives are affected. Reads are only delayed -\n"
"; the data itself is never touched. Too low and textures arrive late. The\n"
"; rate reached can land a little under the number set here.\n"
"; 0 = off (default), or 25-8000\n"
"DataReadMBs = 0\n"
"\n"
"; DEVELOPMENT (read at launch). Create the game's graphics queues at high\n"
"; priority, so the GPU favours drawing the frame over the other queues'\n"
"; work (streaming uploads, compute). An experiment.\n"
"; 0 = off (default), 1 = on\n"
"RaiseDirectQueue = 0\n"
"\n"
"; DEVELOPMENT (live). Also suballocate textures the GPU writes itself (UAV),\n"
"; such as lighting volumes. Off by default: a GPU-written texture can be\n"
"; compressed, and in reused memory it can start with an earlier resource's\n"
"; leftover compression data (one report of a box of colored noise near a\n"
"; store). GPU-written buffers have no compression data and are always\n"
"; suballocated; the game makes these textures mostly while loading.\n"
"; 0 = off (default), 1 = on\n"
"SuballocateGpuWrittenTextures = 0\n"
"\n"
"; DEVELOPMENT (read at launch). Runs ishimurapatch_probe.dll (beside this\n"
"; file) once each time it changes, from 20 seconds after the game starts:\n"
"; reverse-engineering code that is rebuilt while the game runs. Without\n"
"; the file this does nothing.\n"
"; 0 = off (default), 1 = on\n"
"Probe = 0\n";
#endif

// One reader for boot and live (the Mouse Fix rule). Every key falls back to
// `fb` when it is missing: boot passes the declared defaults (a fresh
// Config); live passes the same defaults except Logging, which keeps its
// last value so a deleted Logging line can't silence a session's log. `c`
// and `fb` must be different objects. Ranges are checked here, for both.
// ReadKeys reads one file's sections; `over` (a test run's section, every key
// in one) keeps fb's [Engine] lines, replacing or adding the section's, and
// Engine = 0 there drops them and the texture pool cap.
static void ReadKeys(Config& c, const Config& fb, const char* ini, const char* fix, const char* adv, const char* rfx,
                     const char* fps, const char* eng, bool over)
{
    c.suballocate   = GetPrivateProfileIntA(fix, KEY_SUBALLOCATE, fb.suballocate, ini) ? 1 : 0;
    c.reflex        = GetPrivateProfileIntA(rfx, "Reflex", fb.reflex, ini) ? 1 : 0;
    c.maxFps        = GetPrivateProfileIntA(fps, "MaxFps", fb.maxFps, ini);
    c.dataReadMBs   = GetPrivateProfileIntA(adv, "DataReadMBs", fb.dataReadMBs, ini);
    GetPrivateProfileStringA(fix, "ToggleKey", fb.toggleKey, c.toggleKey, sizeof(c.toggleKey), ini);
    c.blockMB       = GetPrivateProfileIntA(fix, "BlockMB", fb.blockMB, ini);
    c.prewarmBlocks = GetPrivateProfileIntA(fix, "PrewarmBlocks", fb.prewarmBlocks, ini);
    c.maxPoolMB     = GetPrivateProfileIntA(fix, "MaxPoolMB", fb.maxPoolMB, ini);
    c.maxResourceKB = GetPrivateProfileIntA(fix, "MaxResourceKB", fb.maxResourceKB, ini);
    c.hostBlockMB   = GetPrivateProfileIntA(fix, "HostBlockMB", fb.hostBlockMB, ini);
    c.maxHostPoolMB = GetPrivateProfileIntA(fix, "MaxHostPoolMB", fb.maxHostPoolMB, ini);
    c.autoPool = fb.autoPool;
    if (over)
    {
        memcpy(c.engine, fb.engine, sizeof(c.engine));
        c.nEngine = fb.nEngine;
        if (!GetPrivateProfileIntA(eng, "Engine", 1, ini)) { c.nEngine = 0; c.autoPool = 0; }
    }
#ifdef TEST_BUILD
    if (!over)
    {
        c.nEngine = 0;
        if (GetPrivateProfileIntA(fix, "StreamingFix", 1, ini))
        {
            auto& e = c.engine[c.nEngine++];
            strcpy_s(e.cls, sizeof(e.cls), STREAMING_CLS);
            STREAMING_FLD.Get(e.fld);
            strcpy_s(e.val, sizeof(e.val), "0");
            e.cap = false;
        }
    }
#else
    {
        // [Engine]: every "Class.Field = value" line (a run's: replacing the same Class.Field)
        static char sec[8192];
        DWORD len = GetPrivateProfileSectionA(eng, sec, sizeof(sec), ini);
        if (!over) c.nEngine = 0;
        for (char* p = sec; len && *p; p += strlen(p) + 1)
        {
            if (*p == ';' || *p == '#') continue;
            char key[200] = {}, val[64] = {};
            if (sscanf_s(p, " %199[^=] = %63s", key, (unsigned)sizeof(key), val, (unsigned)sizeof(val)) != 2) continue;
            for (char* k = key + strlen(key); k > key && (k[-1] == ' ' || k[-1] == '\t'); ) *--k = 0;
            char* dot = strchr(key, '.');
            if (!dot) continue;
            *dot = 0;
            int i = 0;
            while (i < c.nEngine && (_stricmp(c.engine[i].cls, key) || _stricmp(c.engine[i].fld, dot + 1))) ++i;
            if (i == 16) continue;
            auto& e = c.engine[i];
            strncpy_s(e.cls, sizeof(e.cls), key, _TRUNCATE);
            strncpy_s(e.fld, sizeof(e.fld), dot + 1, _TRUNCATE);
            strcpy_s(e.val, sizeof(e.val), val);
            e.cap = false;
            if (i == c.nEngine) c.nEngine++;
        }
    }
#endif
    c.logging = GetPrivateProfileIntA(adv, "Logging", fb.logging, ini);
    c.hitchMs = GetPrivateProfileIntA(adv, "HitchMs", fb.hitchMs, ini);
    GetPrivateProfileStringA(adv, "CaptureKey", fb.captureKey, c.captureKey, sizeof(c.captureKey), ini);
    c.probe   = GetPrivateProfileIntA(adv, "Probe", fb.probe, ini) ? 1 : 0;
    c.raiseDirectQueue = GetPrivateProfileIntA(adv, "RaiseDirectQueue", fb.raiseDirectQueue, ini) ? 1 : 0;
    c.subGpuTextures   = GetPrivateProfileIntA(adv, "SuballocateGpuWrittenTextures", fb.subGpuTextures, ini) ? 1 : 0;
    c.raiseCopyQueue   = GetPrivateProfileIntA(fix, "RaiseCopyQueue", fb.raiseCopyQueue, ini) ? 1 : 0;
    c.crashInfo        = GetPrivateProfileIntA(adv, "CrashInfo", fb.crashInfo, ini);
    c.fakeVramMB       = GetPrivateProfileIntA(adv, "FakeVramMB", fb.fakeVramMB, ini);
    c.debugLayer       = GetPrivateProfileIntA(adv, "DebugLayer", fb.debugLayer, ini) ? 1 : 0;
}

static void ReadConfig(Config& c, const Config& fb)
{
    ReadKeys(c, fb, g_files.iniPath, INI_FIX, INI_ADV, "Reflex", "FrameRate", "Engine", false);
    if (g_pt.v)   // a test: the file's [Test] keys (every run), then this run's [RunN], over the ini
    {
        char run[16];
        _snprintf_s(run, sizeof(run), _TRUNCATE, "Run%d", g_pt.n);
        for (const char* sec : { "Test", (const char*)run })
        {
            Config b = c;
            ReadKeys(c, b, g_pt.state, sec, sec, sec, sec, sec, true);
        }
    }

    if (c.logging < 0 || c.logging > 3) c.logging = fb.logging;
    if (c.crashInfo < 0 || c.crashInfo > 3) c.crashInfo = fb.crashInfo;
    if (c.hitchMs < 1) c.hitchMs = fb.hitchMs;
    if (c.blockMB < 16 || c.blockMB > 256) c.blockMB = fb.blockMB;
    if (c.prewarmBlocks < 0 || c.prewarmBlocks > 16) c.prewarmBlocks = fb.prewarmBlocks;
    if (c.maxResourceKB < 64 || c.maxResourceKB > 16384) c.maxResourceKB = fb.maxResourceKB;
    if (c.maxPoolMB < 256 || c.maxPoolMB > 16384) c.maxPoolMB = fb.maxPoolMB;
    if (c.maxPoolMB < c.blockMB) c.maxPoolMB = c.blockMB;
    if (c.hostBlockMB < 4 || c.hostBlockMB > 64) c.hostBlockMB = fb.hostBlockMB;
    if (c.maxHostPoolMB < 16 || c.maxHostPoolMB > 2048) c.maxHostPoolMB = fb.maxHostPoolMB;
    if (c.maxHostPoolMB < c.hostBlockMB) c.maxHostPoolMB = c.hostBlockMB;
    if (c.maxFps < 0) c.maxFps = 0;
    if (c.maxFps > 0 && c.maxFps < 20) c.maxFps = 20;
    if (c.maxFps > 2000) c.maxFps = 2000;
    if (c.dataReadMBs && (c.dataReadMBs < 25 || c.dataReadMBs > 8000)) c.dataReadMBs = fb.dataReadMBs;
}

static void LoadConfig()
{
    char dir[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(g_files.module, dir, MAX_PATH);
    char* slash = (n && n < MAX_PATH) ? strrchr(dir, '\\') : NULL;
    if (!slash) return;
    slash[1] = 0;
    _snprintf_s(g_files.iniPath, sizeof(g_files.iniPath), _TRUNCATE, "%sishimurapatch.ini", dir);
    _snprintf_s(g_files.logPath, sizeof(g_files.logPath), _TRUNCATE, "%sishimurapatch.log", dir);
    _snprintf_s(g_files.marksPath, sizeof(g_files.marksPath), _TRUNCATE, "%sishimurapatch_marks.txt", dir);
    _snprintf_s(g_files.memPath, sizeof(g_files.memPath), _TRUNCATE, "%sishimurapatch_memory.txt", dir);
    GetLocalTime(&g_files.started);
    PoolTestStart(dir);
    g_wineMode = DetectWine();

    if (GetFileAttributesA(g_files.iniPath) == INVALID_FILE_ATTRIBUTES)
    {
        FILE* f = NULL;
        if (fopen_s(&f, g_files.iniPath, "wb") == 0 && f)
        {
            fputs(DEFAULT_INI, f);
            fclose(f);
            g_files.iniCreated = true;
            if (g_wineMode)
            {
                WritePrivateProfileStringA(INI_FIX, KEY_SUBALLOCATE, "0", g_files.iniPath);
                WritePrivateProfileStringA(INI_FIX, "ToggleKey", "", g_files.iniPath);
            }
        }
    }
    ReadConfig(g_cfg, Config());    // every key; a missing one = its default
    if (g_wineMode)
    {
        g_cfg.suballocate = 0;
        g_cfg.toggleKey[0] = 0;
    }
}

// ----------------------------------------------------------------------------
// Time: everything is QPC, the clock PresentMon and ETW use, so a log lines
// up with their captures. Stamps are ms since the mod started (qpc0, logged).
// ----------------------------------------------------------------------------
static LONGLONG g_qpcFreq = 1, g_qpc0 = 0;
static inline LONGLONG Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
static inline double Ms(LONGLONG ticks) { return ticks * 1000.0 / (double)g_qpcFreq; }

// ----------------------------------------------------------------------------
// Logging (the Mouse Fix log: one critical section, opened once, shared for
// reading, flushed per line, capped per session)
// ----------------------------------------------------------------------------
struct LazyCs
{
    CRITICAL_SECTION cs;
    volatile LONG    state = 0;   // 0 = uninit, 1 = initializing, 2 = ready
};
static void EnsureCs(LazyCs& l)
{
    LONG st = InterlockedCompareExchange(&l.state, 1, 0);
    if (st == 0)
    {
        InitializeCriticalSection(&l.cs);
        InterlockedExchange(&l.state, 2);
    }
    else while (l.state != 2) Sleep(0);
}

// The log rolls: at LOG_SEGMENT_BYTES, ishimurapatch.log becomes
// ishimurapatch.previous.log (replacing the one before) and a new one starts,
// so a long Logging 3 session keeps going (and F8 keeps working) in at most
// two segments on disk. Each new segment opens with the session's start
// (everything up to "init done") and every setup line so far, so a segment,
// or a capture cut from one, always says which build and settings ran.
struct LogState
{
    LazyCs cs;
    FILE*  file = NULL;
    long   bytes = 0;
    long   rollRetryAt = 0;
    int    segment = 1;
    char*  head = NULL;
    size_t headLen = 0, headCap = 0;
    bool   headDone = false;
};
static LogState g_log;
#ifndef LOG_SEGMENT_MB
#define LOG_SEGMENT_MB 128   // a test build sets a small one (/DLOG_SEGMENT_MB=1) to roll quickly
#endif
static const long LOG_SEGMENT_BYTES = LOG_SEGMENT_MB * 1024L * 1024;
static const size_t LOG_HEAD_MAX = 256 * 1024;
static const char* const LOG_ROLL_MARK = "--- log rolled";

static void PreviousLogPath(char* out, size_t size)
{
    strncpy_s(out, size, g_files.logPath, _TRUNCATE);
    char* dot = strrchr(out, '.');
    if (dot) _snprintf_s(dot, out + size - dot, _TRUNCATE, ".previous.log");
}

static void LogKeepHead(const char* text, size_t n)
{
    if (g_log.headLen + n > LOG_HEAD_MAX) return;
    if (g_log.headLen + n > g_log.headCap)
    {
        size_t cap = g_log.headCap ? g_log.headCap : 16384;
        while (cap < g_log.headLen + n) cap *= 2;
        char* p = (char*)realloc(g_log.head, cap);
        if (!p) return;
        g_log.head = p;
        g_log.headCap = cap;
    }
    memcpy(g_log.head + g_log.headLen, text, n);
    g_log.headLen += n;
}

// Under the log lock.
static void LogRoll()
{
    char prev[MAX_PATH];
    PreviousLogPath(prev, sizeof(prev));
    fclose(g_log.file);
    DeleteFileA(prev);
    bool moved = MoveFileA(g_files.logPath, prev) != 0;
    // A capture reading the log right now keeps it from being renamed:
    // carry on in it and try again after another MB.
    g_log.file = _fsopen(g_files.logPath, moved ? "w" : "a", _SH_DENYWR);
    if (!moved) { g_log.rollRetryAt = g_log.bytes + (1L << 20); return; }
    g_log.bytes = 0;
    g_log.rollRetryAt = 0;
    ++g_log.segment;
    if (!g_log.file) return;
    if (g_log.head) fwrite(g_log.head, 1, g_log.headLen, g_log.file);
    const char* name = strrchr(prev, '\\');
    int n = fprintf(g_log.file, "%s (part %d): the part before this is in %s ---\n", LOG_ROLL_MARK, g_log.segment,
                    name ? name + 1 : prev);
    g_log.bytes = (long)g_log.headLen + (n > 0 ? n : 0);
}

#ifdef TEST_BUILD
// The log's revealing names and words, swapped for neutral ones as each line
// is written. Longest first where one contains another.
static size_t Neutral(const char* in, size_t n, char* out, size_t cap)
{
    static char full[160], fld[64];
    if (!fld[0])
    {
        STREAMING_FLD.Get(fld);
        _snprintf_s(full, sizeof(full), _TRUNCATE, "%s.%s", STREAMING_CLS, fld);
    }
    const char* words[][2] = {
        { full, "StreamingFix" }, { fld, "StreamingFix" }, { STREAMING_CLS, "StreamingFix" },
        { "SuballocateGpuWrittenTextures", "MemoryFixTextures" }, { "Suballocate", "MemoryFix" },
        { "suballocation", "memory fix" }, { "suballocated", "taken by the memory fix" },
        { "SUB: ", "MEM: " }, { "SUB fix", "MEM fix" }, { "[Engine]", "[Streaming]" }, { "ENGINE: ", "STREAMING: " },
        { "RaiseCopyQueue", "QueueFix" }, { "RaiseDirectQueue", "QueueFix2" },
        { "pooled", "reserved" }, { "pools", "caches" }, { "pool", "cache" }, { "Pool", "Cache" },
    };
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; )
    {
        bool hit = false;
        for (auto& w : words)
        {
            size_t k = strlen(w[0]);
            if (k && i + k <= n && memcmp(in + i, w[0], k) == 0)
            {
                size_t m = strlen(w[1]);
                if (o + m >= cap) return o;
                memcpy(out + o, w[1], m); o += m; i += k; hit = true;
                break;
            }
        }
        if (!hit) out[o++] = in[i++];
    }
    return o;
}
#endif

// stampTicks < 0: stamp with now. Stamps are written at Logging 3 only.
static void LogWriteAt(LONGLONG stampTicks, const char* fmt, va_list ap)
{
    char stack[2048];
    char* text = stack;
    int pre = 0;
    if (g_cfg.logging >= 3)
        pre = _snprintf_s(stack, sizeof(stack), _TRUNCATE, "%10.3f| ", Ms((stampTicks < 0 ? Now() : stampTicks) - g_qpc0));
    if (pre < 0) pre = 0;
    va_list count;
    va_copy(count, ap);
    int body = _vscprintf(fmt, count);
    va_end(count);
    if (body < 0) return;
    size_t need = (size_t)pre + body + 2;
    if (need > sizeof(stack))
    {
        text = (char*)malloc(need);
        if (!text) return;
        memcpy(text, stack, pre);
    }
    vsnprintf(text + pre, need - pre, fmt, ap);
    size_t len = (size_t)pre + body;
    text[len++] = '\n';
#ifdef TEST_BUILD
    {
        size_t cap = len * 2 + 64;
        char* swapped = (char*)malloc(cap);
        if (!swapped) { if (text != stack) free(text); return; }
        len = Neutral(text, len, swapped, cap);
        if (text != stack) free(text);
        text = swapped;
    }
#endif

    EnsureCs(g_log.cs);
    EnterCriticalSection(&g_log.cs.cs);
    if (!g_log.file)
    {
        char prev[MAX_PATH];   // the last launch's, if it rolled
        PreviousLogPath(prev, sizeof(prev));
        DeleteFileA(prev);
        g_log.file = _fsopen(g_files.logPath, "w", _SH_DENYWR);
    }
    if (g_log.file)
    {
        fwrite(text, 1, len, g_log.file);
        g_log.bytes += (long)len;
        if (!g_log.headDone || strncmp(text + pre, "setup:", 6) == 0) LogKeepHead(text, len);
        if (!g_log.headDone && strstr(text + pre, "--- ishimurapatch init done ---")) g_log.headDone = true;
        if (g_log.bytes > LOG_SEGMENT_BYTES && g_log.bytes >= g_log.rollRetryAt) LogRoll();
        if (g_log.file) fflush(g_log.file);
    }
    LeaveCriticalSection(&g_log.cs.cs);
    if (text != stack) free(text);
}
static void Log(const char* fmt, ...)
{
    if (!g_cfg.logging || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(-1, fmt, ap); va_end(ap);
}
static void LogAt(LONGLONG stampTicks, const char* fmt, ...)
{
    if (!g_cfg.logging || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(stampTicks, fmt, ap); va_end(ap);
}
// Lines that come during play (Logging 2 and 3); Logging 1 stays quiet after
// startup, with errors only.
static void Log2(const char* fmt, ...)
{
    if (g_cfg.logging < 2 || !g_files.logPath[0]) return;
    va_list ap; va_start(ap, fmt); LogWriteAt(-1, fmt, ap); va_end(ap);
}

#include "frostbite.h"   // type records, memory scans, live settings objects

// ----------------------------------------------------------------------------
// Threads: a slot per thread that calls a hook, holding its name and this
// frame's totals. The names are the engine's own (Job0-Job13, RenderLoop...).
// ----------------------------------------------------------------------------
struct ThreadSlot
{
    DWORD          tid;
    char           name[48];
    volatile LONG64 createTicks;  // this frame, inside create calls
    volatile LONG64 waitTicks;    // this frame, residency waits inside them
    volatile LONG   creates;
};
static const int MAX_SLOTS = 256;
static ThreadSlot     g_slots[MAX_SLOTS];
static volatile LONG  g_slotCount = 0;
static thread_local int      t_slot = -1;
static thread_local int      t_inCreate = 0;
static thread_local LONGLONG t_waitTicks = 0;   // running total of this thread's KMT waits

typedef HRESULT (WINAPI* PFN_GetThreadDescription)(HANDLE, PWSTR*);
static PFN_GetThreadDescription p_GetThreadDescription;

static int MySlot()
{
    if (t_slot >= 0) return t_slot;
    LONG i = InterlockedIncrement(&g_slotCount) - 1;
    if (i >= MAX_SLOTS) { t_slot = MAX_SLOTS - 1; return t_slot; }   // overflow shares the last
    ThreadSlot& s = g_slots[i];
    s.tid = GetCurrentThreadId();
    s.name[0] = 0;
    PWSTR w = NULL;
    if (p_GetThreadDescription && SUCCEEDED(p_GetThreadDescription(GetCurrentThread(), &w)) && w)
    {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.name, sizeof(s.name), NULL, NULL);
        LocalFree(w);
    }
    if (!s.name[0]) _snprintf_s(s.name, sizeof(s.name), _TRUNCATE, "tid%lu", s.tid);
    t_slot = i;
    return i;
}

// ----------------------------------------------------------------------------
// This frame's totals (between one Present and the next)
// ----------------------------------------------------------------------------
enum Kind : unsigned short
{
    K_COMMITTED, K_COMMITTED1, K_COMMITTED2, K_COMMITTED3, K_HEAP, K_HEAP1,
    K_PLACED, K_PLACED1, K_PLACED2, K_RESERVED, K_RESERVED1, K_RESERVED2,
    K_MAKERESIDENT, K_EVICT, K_ENQUEUE, K_FRAME,
    K_SUB, K_SUB1, K_SUB2, K_SUB3,   // a committed request made placed by the fix
    K_COUNT
};
static const char* KIND_NAME[K_COUNT] = {
    "committed", "committed1", "committed2", "committed3", "heap", "heap1",
    "placed", "placed1", "placed2", "reserved", "reserved1", "reserved2",
    "MakeResident", "Evict", "EnqueueMakeResident", "FRAME",
    "sub", "sub1", "sub2", "sub3" };
enum Cat { C_COMMITTED, C_HEAP, C_PLACED, C_RESERVED, C_RESIDENCY, C_SUB, C_FRAME, C_COUNT };
static Cat CatOf(Kind k)
{
    switch (k)
    {
    case K_COMMITTED: case K_COMMITTED1: case K_COMMITTED2: case K_COMMITTED3: return C_COMMITTED;
    case K_HEAP: case K_HEAP1:                                                 return C_HEAP;
    case K_PLACED: case K_PLACED1: case K_PLACED2:                             return C_PLACED;
    case K_RESERVED: case K_RESERVED1: case K_RESERVED2:                       return C_RESERVED;
    case K_SUB: case K_SUB1: case K_SUB2: case K_SUB3:                         return C_SUB;
    case K_FRAME:                                                              return C_FRAME;
    default:                                                                   return C_RESIDENCY;
    }
}

struct FrameAcc
{
    volatile LONG   count[C_COUNT];
    volatile LONG64 createTicks;      // thread-time inside create calls
    volatile LONG64 waitTicks;        // residency waits inside them
    volatile LONG64 otherWaitTicks;   // KMT waits outside any create call
    volatile LONG64 bytes;
};
static FrameAcc g_frame;

// ----------------------------------------------------------------------------
// The event ring (Logging 3): hooks claim a slot with one interlocked add,
// fill it and publish it with its sequence number; the writer thread drains
// it into the log. A lapped slot is counted as dropped, never blocked on.
// ----------------------------------------------------------------------------
struct Event
{
    volatile LONG64 seq;      // index + 1 once published
    LONGLONG qpc, dur, wait, extra;
    UINT64   bytes, width;
    DWORD    tid;
    int      slot;
    unsigned short kind, heapType, dim, mips;
    UINT32   heapFlags, resFlags, format, count, height, depth;
    LONG     hr;
};
static const LONG64 RING_SIZE = 1 << 17;   // ~65 s at the busiest rates seen
static Event*         g_ring = NULL;
static volatile LONG64 g_ringHead = 0;

static Event* RingClaim(LONG64& idx)
{
    idx = InterlockedIncrement64(&g_ringHead) - 1;
    Event* e = &g_ring[idx & (RING_SIZE - 1)];
    InterlockedExchange64(&e->seq, 0);
    return e;
}
static void RingPublish(Event* e, LONG64 idx) { InterlockedExchange64(&e->seq, idx + 1); }

// ----------------------------------------------------------------------------
// The device hooks
// ----------------------------------------------------------------------------
struct CallScope
{
    LONGLONG t0, w0;
    int      slot;
    CallScope() { slot = MySlot(); ++t_inCreate; w0 = t_waitTicks; t0 = Now(); }
};

static UINT64 ResourceBytes(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd)
{
    if (!d || !rd) return 0;
    D3D12_RESOURCE_ALLOCATION_INFO ai = d->GetResourceAllocationInfo(0, 1, rd);
    return ai.SizeInBytes == UINT64_MAX ? 0 : ai.SizeInBytes;
}

static void CrashSeen(HRESULT presentHr);   // the crash file, below

// The cost is taken before anything here runs: sizing and recording are
// outside the timed window.
static void Finish(const CallScope& s, Kind k, HRESULT hr, UINT64 bytes,
                   const D3D12_HEAP_PROPERTIES* hp, UINT32 heapFlags,
                   const D3D12_RESOURCE_DESC* rd, UINT32 count)
{
    LONGLONG t1 = Now();
    LONGLONG dur = t1 - s.t0, wait = t_waitTicks - s.w0;
    --t_inCreate;
    if (hr == DXGI_ERROR_DEVICE_REMOVED) CrashSeen(hr);   // the report now: a program can quit on this before the watcher looks

    Cat c = CatOf(k);
    InterlockedIncrement(&g_frame.count[c]);
    InterlockedAdd64(&g_frame.createTicks, dur);
    InterlockedAdd64(&g_frame.waitTicks, wait);
    if (SUCCEEDED(hr) && (c == C_COMMITTED || c == C_HEAP || c == C_SUB))
        InterlockedAdd64(&g_frame.bytes, (LONG64)bytes);
    ThreadSlot& ts = g_slots[s.slot];
    InterlockedAdd64(&ts.createTicks, dur);
    InterlockedAdd64(&ts.waitTicks, wait);
    InterlockedIncrement(&ts.creates);

    if (g_cfg.logging >= 3 && g_ring)
    {
        LONG64 idx;
        Event* e = RingClaim(idx);
        e->qpc = s.t0; e->dur = dur; e->wait = wait; e->extra = 0;
        e->bytes = bytes; e->tid = ts.tid; e->slot = s.slot; e->kind = k; e->hr = hr;
        e->heapType = hp ? (unsigned short)hp->Type : 0;
        e->heapFlags = heapFlags; e->count = count;
        if (rd)
        {
            e->dim = (unsigned short)rd->Dimension; e->width = rd->Width; e->height = rd->Height;
            e->depth = rd->DepthOrArraySize; e->mips = rd->MipLevels; e->format = rd->Format;
            e->resFlags = rd->Flags;
        }
        else { e->dim = 0; e->width = 0; e->height = 0; e->depth = 0; e->mips = 0; e->format = 0; e->resFlags = 0; }
        RingPublish(e, idx);
    }
}

#define DESC(rd1) ((const D3D12_RESOURCE_DESC*)(rd1))   // DESC1 extends DESC; the prefix is the same

typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR1)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR2)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCR3)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
    const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*,
    ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CH)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CH1)(ID3D12Device*, const D3D12_HEAP_DESC*,
    ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR1)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPR2)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*,
    D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR1)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRR2)(ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_BARRIER_LAYOUT,
    const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_RES)(ID3D12Device*, UINT, ID3D12Pageable* const*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_ENQ)(ID3D12Device*, D3D12_RESIDENCY_FLAGS, UINT,
    ID3D12Pageable* const*, ID3D12Fence*, UINT64);
typedef HRESULT (STDMETHODCALLTYPE* PFN_SRP)(ID3D12Device*, UINT, ID3D12Pageable* const*, const D3D12_RESIDENCY_PRIORITY*);

static PFN_CCR  o_CCR;  static PFN_CCR1 o_CCR1; static PFN_CCR2 o_CCR2; static PFN_CCR3 o_CCR3;
static PFN_CH   o_CH;   static PFN_CH1  o_CH1;
static PFN_CPR  o_CPR;  static PFN_CPR1 o_CPR1; static PFN_CPR2 o_CPR2;
static PFN_CRR  o_CRR;  static PFN_CRR1 o_CRR1; static PFN_CRR2 o_CRR2;
static PFN_RES  o_MakeResident, o_Evict;
static PFN_ENQ  o_Enqueue;

// ----------------------------------------------------------------------------
// Pipelines and command allocators: timed and counted, never changed. A
// pipeline the driver has to compile can take tens of ms on whichever thread
// asks for it, so a hitch line that shows one points at shaders rather than
// memory. Command allocators hold GPU memory the engine may never give back
// (Oblivion Remastered's engine keeps every one it ever made); the running
// count per queue type shows whether this one does too.
// ----------------------------------------------------------------------------
typedef HRESULT (STDMETHODCALLTYPE* PFN_CGPS)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCPS)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CPL)(ID3D12Device*, const void*, SIZE_T, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCA)(ID3D12Device*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
static PFN_CGPS o_CGPS; static PFN_CCPS o_CCPS; static PFN_CPS o_CPS;
static PFN_CPL  o_CPL;  static PFN_CCA  o_CCA;

struct PsoAcc
{
    volatile LONG   frameCount;       // this frame
    volatile LONG64 frameTicks;
    volatile LONG64 frameLongest;
    volatile LONG   libraries;        // the session
    volatile LONG   allocators[8];    // the session, by D3D12_COMMAND_LIST_TYPE
};
static PsoAcc g_pso;

static void PsoDone(LONGLONG t0)
{
    LONGLONG d = Now() - t0;
    InterlockedIncrement(&g_pso.frameCount);
    InterlockedAdd64(&g_pso.frameTicks, d);
    for (LONG64 m = g_pso.frameLongest; d > m; m = g_pso.frameLongest)
        if (InterlockedCompareExchange64(&g_pso.frameLongest, d, m) == m) break;
}
static HRESULT STDMETHODCALLTYPE h_CGPS(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    HRESULT hr = o_CGPS(d, desc, riid, pp);
    PsoDone(t0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCPS(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    HRESULT hr = o_CCPS(d, desc, riid, pp);
    PsoDone(t0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPS(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp)
{
    LONGLONG t0 = Now();
    HRESULT hr = o_CPS(d, desc, riid, pp);
    PsoDone(t0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPL(ID3D12Device* d, const void* blob, SIZE_T size, REFIID riid, void** pp)
{
    HRESULT hr = o_CPL(d, blob, size, riid, pp);
    if (InterlockedIncrement(&g_pso.libraries) == 1)
        Log("PIPELINES: the game made a pipeline library (%llu KB from its cache, 0x%08lX) - pipelines loaded from it aren't timed",
            (unsigned long long)(size >> 10), (unsigned long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCA(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** pp)
{
    HRESULT hr = o_CCA(d, type, riid, pp);
    if (SUCCEEDED(hr) && (unsigned)type < 8) InterlockedIncrement(&g_pso.allocators[type]);
    return hr;
}

// ----------------------------------------------------------------------------
// Graphics memory: the game's adapter (by the device's LUID) reports how much
// memory the game uses on the card and in system RAM, against the budget
// Windows gives it. Past the card's budget Windows moves allocations out to
// system RAM, where the GPU reaches them more slowly. The pools grow only with
// room under the budget and hand empty blocks back near it (SubGrow,
// SubGiveBack). The adapter is opened on the pools' grow thread, never inside
// one of the game's calls, and holds no reference to the device.
// ----------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_CreateDXGIFactory2)(UINT, REFIID, void**);
static LUID g_adapterLuid;
static volatile LONG g_adapterKnown = 0;   // 1 once PatchDevice has the LUID
static IDXGIAdapter3* volatile g_adapter = NULL;
static char g_cardName[192];               // "name, N MB": the texture pool's memory is per card

// On the grow thread only.
static void OpenAdapter()
{
    static bool tried = false;
    if (g_adapter || tried || !g_adapterKnown) return;
    tried = true;
    PFN_CreateDXGIFactory2 pCreate = (PFN_CreateDXGIFactory2)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    IDXGIFactory4* fac = NULL;
    IDXGIAdapter3* a = NULL;
    if (pCreate && SUCCEEDED(pCreate(0, IID_PPV_ARGS(&fac))))
    {
        if (SUCCEEDED(fac->EnumAdapterByLuid(g_adapterLuid, IID_PPV_ARGS(&a))))
        {
            DXGI_ADAPTER_DESC2 d = {};
            a->GetDesc2(&d);
            // The driver's version as Windows lists it; NVIDIA's own number is its last five digits (32.0.15.6614 = 566.14)
            char drv[64] = "driver version n/a";
            LARGE_INTEGER v = {};
            if (SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
            {
                unsigned p3 = HIWORD(v.LowPart), p4 = LOWORD(v.LowPart);
                int n = _snprintf_s(drv, sizeof(drv), _TRUNCATE, "driver %u.%u.%u.%u", HIWORD(v.HighPart), LOWORD(v.HighPart), p3, p4);
                if (d.VendorId == 0x10DE && n > 0)
                    _snprintf_s(drv + n, sizeof(drv) - n, _TRUNCATE, " (NVIDIA %u.%02u)", (p3 % 10) * 100 + p4 / 100, p4 % 100);
            }
            Log("graphics memory: %ls, %llu MB on the card | %s", d.Description, (unsigned long long)(d.DedicatedVideoMemory >> 20), drv);
            _snprintf_s(g_cardName, sizeof(g_cardName), _TRUNCATE, "%ls, %llu MB", d.Description, (unsigned long long)(d.DedicatedVideoMemory >> 20));
            g_adapter = a;
        }
        fac->Release();
    }
    if (!g_adapter) Log("graphics memory: the game's adapter could not be opened - no VRAM numbers, pools grow to their caps");
}

// The card's memory (local) or system RAM's share (non-local); false until the
// adapter is open. A /DSUB_BUDGET_TEST_MB build pretends the card's budget is
// that size, to see the budget rules work in the test app.
static bool MemoryInfo(bool local, DXGI_QUERY_VIDEO_MEMORY_INFO& m)
{
    IDXGIAdapter3* a = g_adapter;
    if (!a || FAILED(a->QueryVideoMemoryInfo(0, local ? DXGI_MEMORY_SEGMENT_GROUP_LOCAL : DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &m)))
        return false;
#ifdef SUB_BUDGET_TEST_MB
    if (local) m.Budget = (UINT64)SUB_BUDGET_TEST_MB << 20;
#endif
    return true;
}

static void VramText(char* out, size_t n)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO card = {}, sys = {};
    if (!MemoryInfo(true, card)) { _snprintf_s(out, n, _TRUNCATE, "VRAM n/a"); return; }
    MemoryInfo(false, sys);
    _snprintf_s(out, n, _TRUNCATE, "VRAM %.0f of %.0f MB budget%s, %.0f MB in system RAM",
                card.CurrentUsage / 1048576.0, card.Budget / 1048576.0, card.CurrentUsage > card.Budget ? " (OVER)" : "",
                sys.CurrentUsage / 1048576.0);
}

// ----------------------------------------------------------------------------
// Suballocation: 64 KB pages in large heaps, one bitmap per heap, first fit.
// Three pools, one per heap type the game makes small committed resources
// in: DEFAULT (GPU-only: textures and buffers), UPLOAD and READBACK (CPU-
// visible: buffers only, the only kind D3D12 allows there). Each pool stops
// growing at its cap and falls back to committed. A grower thread keeps a
// block's worth of free space in every pool so a burst never waits for a new
// heap (0.2.0 added blocks mid-pass, at ~4 ms each); a pool that still runs
// dry makes one itself, outside the lock.
//
// The pools' heaps hold the device, so they must not outlive the game's use
// of it: after a device-removed error the game destroys everything and makes
// a new device, and while anything still holds the old one D3D12 hands that
// broken device back. So each queue the game makes carries a watcher, and
// when the last one on the pools' device is destroyed (a reset, or the game
// closing) the pools let go of their heaps ("retire"). A block that still has
// pooled resources in it keeps its bookkeeping until the last one goes (D3D12
// keeps the heap alive for them meanwhile). The next resource the game
// creates on a device with live queues moves the pools there.
// ----------------------------------------------------------------------------
static const UINT64 SUB_PAGE = 65536;
static const int SUB_MAX_BLOCKS = 256;
struct SubPool;
struct SubBlock
{
    SubPool*    pool;
    ID3D12Heap* heap;        // null once retired
    UINT64*     bits;        // 1 = page in use
    UINT        pages, freePages;
    bool        retired;     // out of its pool; deleted when its last page is freed
    // Residency priority (h_SetResidencyPriority): D3D12 sets it per heap, so a block's is the highest any of its
    // resources has - the game's own value where it set one, NORMAL where it didn't - and it comes back down
    // as they are lowered or freed. Up to 8 distinct values are counted; a 9th or later counts at its highest.
    UINT        residents;                    // pooled resources in it
    struct { UINT prio, count; } prios[8];    // the priorities the game set on residents, and how many each
    UINT        overflowMax;                  // the highest of any further values, until the block empties
    UINT        applied;                      // what the heap is set to (0: never set - D3D12's default, NORMAL)
};
enum PoolId { POOL_DEFAULT, POOL_UPLOAD, POOL_READBACK, POOL_COUNT };
struct SubPool
{
    const char*      name;
    D3D12_HEAP_TYPE  type;
    D3D12_HEAP_FLAGS heapFlags;
    UINT64           blockBytes, maxResource;
    int              maxBlocks, prewarm;
    SubBlock*        blocks[SUB_MAX_BLOCKS];
    volatile LONG    count;
    volatile LONG64  totalPages, freePages;
};
// The game's live queues per device, from the queue watchers.
struct DeviceQueues { ID3D12Device* dev; LONG live; };
static const int SUB_MAX_DEVICES = 8;

struct SubState
{
    SRWLOCK        lock = SRWLOCK_INIT;
    SubPool        pools[POOL_COUNT] = {};
    volatile LONG  on = 0;
    // The device the pools are on; null when retired. Not a reference: while
    // set, the pools' heaps or the game's watched queues hold it, and it is
    // cleared (under the lock) before either lets go.
    ID3D12Device*  dev = NULL;
    bool           tierOk = false;
    HANDLE         growEvent = NULL;
    DeviceQueues   devices[SUB_MAX_DEVICES] = {};
    volatile LONG  live = 0, made = 0, fellBack = 0, heapFails = 0, capped = 0;
    volatile LONG  budgetHeld = 0, givenBack = 0;   // growth held at the memory budget; empty blocks handed back
    volatile LONG  priorityMoved = 0;               // residency priorities asked for pooled resources, set on their blocks
    // per STATS window: the priorities the game asked for pooled resources (minimum, low, normal, high, maximum),
    // for the rest, and how often a block's heap priority changed
    volatile LONG  prioAsked[5] = {}, prioOthers = 0, prioChanged = 0;
    bool           heldLogged = false;                // "not growing" said once per stretch near the budget
};
static SubState g_sub;

// {7B3E6A51-2C4D-4F88-9A1E-5D2B8C0F4E17}: our tracker's private-data key
static const GUID SUB_TRACKER_GUID = { 0x7b3e6a51, 0x2c4d, 0x4f88, { 0x9a, 0x1e, 0x5d, 0x2b, 0x8c, 0x0f, 0x4e, 0x17 } };

struct SubSlot { SubBlock* block; UINT first, pages; };

static void SubSetupPools()
{
    struct { const char* name; D3D12_HEAP_TYPE type; D3D12_HEAP_FLAGS flags; int blockMB, maxMB, prewarm; } def[POOL_COUNT] = {
        { "DEFAULT",  D3D12_HEAP_TYPE_DEFAULT,  D3D12_HEAP_FLAG_CREATE_NOT_ZEROED,
          g_cfg.blockMB, g_cfg.maxPoolMB, g_cfg.prewarmBlocks },
        { "UPLOAD",   D3D12_HEAP_TYPE_UPLOAD,   D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.maxHostPoolMB, 1 },
        { "READBACK", D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
          g_cfg.hostBlockMB, g_cfg.maxHostPoolMB, 1 },
    };
    for (int i = 0; i < POOL_COUNT; ++i)
    {
        SubPool& p = g_sub.pools[i];
        p.name = def[i].name; p.type = def[i].type; p.heapFlags = def[i].flags;
        p.blockBytes = (UINT64)def[i].blockMB << 20;
        p.maxBlocks = def[i].maxMB / def[i].blockMB;
        if (p.maxBlocks > SUB_MAX_BLOCKS) p.maxBlocks = SUB_MAX_BLOCKS;
        p.prewarm = def[i].prewarm < p.maxBlocks ? def[i].prewarm : p.maxBlocks;
        // a resource never takes more than half a block, so one never strands most of one
        UINT64 cap = (UINT64)g_cfg.maxResourceKB * 1024;
        p.maxResource = cap < p.blockBytes / 2 ? cap : p.blockBytes / 2;
        if (g_pt.v && !(i == POOL_DEFAULT ? g_pt.v->def : g_pt.v->host)) p.maxBlocks = p.prewarm = 0;   // takes nothing
        if (g_pt.v && g_pt.v->zeroed) p.heapFlags &= ~D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
        if (g_pt.v && g_pt.v->noPrewarm) p.prewarm = 0;
        if (g_pt.v && i == POOL_DEFAULT && g_pt.v->heapOnly)
            p.heapFlags |= g_pt.v->heapOnly == 1 ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    }
}

static double PoolMB(LONG64 pages) { return pages * (double)SUB_PAGE / 1048576.0; }

// One line per pool, for STATS, the toggle and new blocks.
static void SubSummary(char* out, size_t n)
{
    int p = 0; out[0] = 0;
    for (int i = 0; i < POOL_COUNT; ++i)
    {
        const SubPool& s = g_sub.pools[i];
        p += _snprintf_s(out + p, n - p, _TRUNCATE, "%s%s %ld x %llu MB, %.1f MB used",
                         i ? " | " : "", s.name, s.count, s.blockBytes >> 20, PoolMB(s.totalPages - s.freePages));
    }
}

// The budget rules. A pool grows only if the new block leaves at least 10% of
// the budget free; empty blocks go back above 95% (SubGiveBack). The gap
// keeps a block from being handed back and made again in a loop. The card's
// budget for DEFAULT; system RAM's for UPLOAD and READBACK.
static const double SUB_GROW_BELOW = 0.90, SUB_GIVE_ABOVE = 0.95;
static bool SubBudgetRoom(const SubPool& p)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!MemoryInfo(p.type == D3D12_HEAP_TYPE_DEFAULT, m) || !m.Budget) return true;   // no numbers: the caps alone
    return m.CurrentUsage + p.blockBytes <= (UINT64)(m.Budget * SUB_GROW_BELOW);
}

// Makes one heap outside the lock, then adds it under the lock - if the pools
// are still on the device it was made on (they may have retired meanwhile).
static SubBlock* SubGrow(SubPool& p, const char* why)
{
    if (!SubBudgetRoom(p))
    {
        InterlockedIncrement(&g_sub.budgetHeld);
        if (!g_sub.heldLogged)
        {
            g_sub.heldLogged = true;
            char vram[160];
            VramText(vram, sizeof(vram));
            Log2("SUB: %s pool not growing - near the memory budget (%s); new resources are made the normal way", p.name, vram);
        }
        return NULL;
    }
    AcquireSRWLockExclusive(&g_sub.lock);
    ID3D12Device* dev = g_sub.dev;
    if (dev) dev->AddRef();   // alive while set (see SubState); held across the unlocked heap creation
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!o_CH || !dev || p.count >= p.maxBlocks)
    {
        if (dev) dev->Release();
        return NULL;
    }
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = p.blockBytes;
    hd.Properties.Type = p.type;
    hd.Flags = p.heapFlags;   // DEFAULT on tier 2: buffers and all textures together
    ID3D12Heap* heap = NULL;
    LONGLONG t0 = Now();
    if (FAILED(o_CH(dev, &hd, IID_PPV_ARGS(&heap))) || !heap)
    {
        dev->Release();
        InterlockedIncrement(&g_sub.heapFails);
        Log("SUB: %s block FAILED to create (%llu MB) - that pool falls back to committed until one fits", p.name, p.blockBytes >> 20);
        return NULL;
    }
    double ms = Ms(Now() - t0);
    {
        static volatile LONG serial[POOL_COUNT];   // a name DRED can report if the GPU faults in a block
        wchar_t nm[64];
        swprintf_s(nm, L"Ishimura Patch %hs block %ld", p.name, InterlockedIncrement(&serial[&p - g_sub.pools]));
        heap->SetName(nm);
    }
    SubBlock* b = new SubBlock();
    b->pool = &p;
    b->heap = heap;
    b->pages = (UINT)(p.blockBytes / SUB_PAGE);
    b->freePages = b->pages;
    b->bits = new UINT64[(b->pages + 63) / 64]();
    AcquireSRWLockExclusive(&g_sub.lock);
    bool room = g_sub.dev == dev && p.count < p.maxBlocks;
    if (room)
    {
        p.blocks[p.count] = b;
        InterlockedIncrement(&p.count);
        InterlockedAdd64(&p.totalPages, b->pages);
        InterlockedAdd64(&p.freePages, b->pages);
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    // two growers raced past the cap, or the pools retired meanwhile
    if (!room) { heap->Release(); delete[] b->bits; delete b; }
    dev->Release();
    if (!room) return NULL;
    if (why)
        Log2("SUB: %s block %ld added (%s, %.1f ms) | %.0f MB pooled, %.1f MB used", p.name, p.count, why, ms,
            PoolMB(p.totalPages), PoolMB(p.totalPages - p.freePages));
    return b;
}

static int SubFindRun(const SubBlock* b, UINT n)
{
    for (UINT p = 0; p + n <= b->pages; )
    {
        if ((p & 63) == 0 && b->bits[p >> 6] == ~0ull) { p += 64; continue; }
        UINT i = 0;
        while (i < n && !((b->bits[(p + i) >> 6] >> ((p + i) & 63)) & 1)) ++i;
        if (i == n) return (int)p;
        p += i + 1;
    }
    return -1;
}
static void SubMark(SubBlock* b, UINT first, UINT n, bool used)
{
    for (UINT p = first; p < first + n; ++p)
    {
        UINT64 m = 1ull << (p & 63);
        if (used) b->bits[p >> 6] |= m; else b->bits[p >> 6] &= ~m;
    }
}

// On success the slot's heap comes with a reference for the caller (heap),
// so a retirement racing the placement can't free it underneath.
static bool SubAllocFrom(SubPool& p, UINT n, SubSlot& out, ID3D12Heap*& heap)
{
    bool ok = false;
    AcquireSRWLockExclusive(&g_sub.lock);
    for (LONG i = 0; i < p.count && !ok; ++i)
    {
        SubBlock* b = p.blocks[i];
        if (b->freePages < n) continue;
        int r = SubFindRun(b, n);
        if (r < 0) continue;
        SubMark(b, (UINT)r, n, true);
        b->freePages -= n;
        ++b->residents;
        InterlockedAdd64(&p.freePages, -(LONG64)n);
        out.block = b; out.first = (UINT)r; out.pages = n;
        heap = b->heap;
        heap->AddRef();
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    return ok;
}

static bool SubAlloc(SubPool& p, UINT64 bytes, SubSlot& out, ID3D12Heap*& heap)
{
    UINT n = (UINT)((bytes + SUB_PAGE - 1) / SUB_PAGE);
    bool ok = SubAllocFrom(p, n, out, heap);
    if (!ok)
    {
        if (p.count >= p.maxBlocks) { InterlockedIncrement(&g_sub.capped); return false; }
        ok = SubGrow(p, "ran dry mid-burst") && SubAllocFrom(p, n, out, heap);
    }
    if (p.freePages < (LONG64)(p.blockBytes / SUB_PAGE) && p.count < p.maxBlocks && g_sub.growEvent)
        SetEvent(g_sub.growEvent);   // keep a block's worth free ahead of the next burst
    return ok;
}
// Under the lock: count one resident's priority in (d = 1) or out (d = -1); 0 = never set.
static void SubPrioCount(SubBlock* b, UINT p, int d)
{
    if (!p) return;
    for (auto& e : b->prios)
        if (e.count && e.prio == p) { e.count += d; return; }
    if (d < 0) return;   // it was counted at overflowMax: stays there until the block empties
    for (auto& e : b->prios)
        if (!e.count) { e.prio = p; e.count = 1; return; }
    if (p > b->overflowMax) b->overflowMax = p;
}
// Under the lock: the priority the block's heap should have.
static UINT SubPrioWanted(const SubBlock* b)
{
    UINT set = 0, top = b->overflowMax;
    for (const auto& e : b->prios)
        if (e.count) { set += e.count; if (e.prio > top) top = e.prio; }
    if (b->residents > set && (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL > top) top = D3D12_RESIDENCY_PRIORITY_NORMAL;
    return top ? top : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL;
}
static int SubPrioLevel(UINT p)   // 0 minimum .. 4 maximum, for the log
{
    return p < D3D12_RESIDENCY_PRIORITY_LOW ? 0 : p < D3D12_RESIDENCY_PRIORITY_NORMAL ? 1 : p < D3D12_RESIDENCY_PRIORITY_HIGH ? 2
         : p < D3D12_RESIDENCY_PRIORITY_MAXIMUM ? 3 : 4;
}

static void SubFree(const SubSlot& s, UINT prio = 0)
{
    SubBlock* b = s.block;
    AcquireSRWLockExclusive(&g_sub.lock);
    SubMark(b, s.first, s.pages, false);
    b->freePages += s.pages;
    --b->residents;
    SubPrioCount(b, prio, -1);
    if (!b->residents) { memset(b->prios, 0, sizeof(b->prios)); b->overflowMax = 0; }
    // its priority may come down now: the grower thread sets it (no D3D12 call from inside a resource's release)
    bool lower = b->heap && b->applied && SubPrioWanted(b) != b->applied && g_sub.growEvent;
    bool done = b->retired && b->freePages == b->pages;   // a retired block's last resource is gone
    if (!b->retired) InterlockedAdd64(&b->pool->freePages, s.pages);
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (lower) SetEvent(g_sub.growEvent);
    if (done) { delete[] b->bits; delete b; }
}

// The pools let go of their device: every heap reference is dropped, and
// blocks still holding pooled resources are kept, retired, until their last
// one goes. Heaps are released outside the lock (the last one may take the
// device with it).
static void SubRetire(const char* why)
{
    ID3D12Heap* heaps[POOL_COUNT * SUB_MAX_BLOCKS];   // 6 KB on the stack
    int count = 0, kept = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    if (!g_sub.dev) { ReleaseSRWLockExclusive(&g_sub.lock); return; }
    for (SubPool& p : g_sub.pools)
    {
        for (LONG i = 0; i < p.count; ++i)
        {
            SubBlock* b = p.blocks[i];
            heaps[count++] = b->heap;
            b->heap = NULL;
            if (b->freePages == b->pages) { delete[] b->bits; delete b; }
            else { b->retired = true; ++kept; }
            p.blocks[i] = NULL;
        }
        p.count = 0;
        p.totalPages = p.freePages = 0;
    }
    g_sub.dev = NULL;
    ReleaseSRWLockExclusive(&g_sub.lock);
    for (int i = 0; i < count; ++i) heaps[i]->Release();
    Log("SUB: pools retired (%s) - %d heaps let go, %d still in use by the game's resources until they go", why, count, kept);
}

// Moves the retired pools to d, if the game has live queues on it (a device
// it's using, not one it made and dropped). Blocks are made as needed.
static bool SubAdopt(ID3D12Device* d)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    bool ok = false;
    if (!g_sub.dev)
        for (const DeviceQueues& dq : g_sub.devices)
            if (dq.dev == d && dq.live > 0) ok = true;
    if (ok) g_sub.dev = d;
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (ok) Log("SUB: pools moved to the game's new device %p - blocks are made as needed", d);
    return ok;
}

// A queue watcher: held by one of the game's queues as private data, released
// by D3D12 when it destroys the queue. When a device's last watched queue goes
// and the pools are on it, they retire.
// {3C8F2D14-6A9B-4E07-B5C1-8D2E4F6A9B30}
static const GUID QUEUE_WATCH_GUID = { 0x3c8f2d14, 0x6a9b, 0x4e07, { 0xb5, 0xc1, 0x8d, 0x2e, 0x4f, 0x6a, 0x9b, 0x30 } };

static void SubQueueGone(ID3D12Device* dev)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    bool retire = false;
    for (DeviceQueues& dq : g_sub.devices)
        if (dq.dev == dev && dq.live > 0 && --dq.live == 0)
        {
            retire = dev == g_sub.dev;
            dq.dev = NULL;   // the entry is free again
        }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (retire) SubRetire("the game destroyed its last queue on the device");
}

struct QueueWatch final : IUnknown
{
    volatile LONG ref = 1;
    ID3D12Device* dev;   // not a reference: compared only
    explicit QueueWatch(ID3D12Device* d) : dev(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown)) { *pp = this; AddRef(); return S_OK; }
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0)
        {
            SubQueueGone(dev);
            delete this;
        }
        return (ULONG)r;
    }
};

static thread_local bool t_probeQueue = false;   // set while the mod makes its own probe queue: not the game's

// A queue the game just made on dev: count it, and watch for its end.
static void SubWatchQueue(ID3D12Device* dev, ID3D12CommandQueue* q)
{
    AcquireSRWLockExclusive(&g_sub.lock);
    DeviceQueues* slot = NULL;
    for (DeviceQueues& dq : g_sub.devices) if (dq.dev == dev) slot = &dq;
    for (DeviceQueues& dq : g_sub.devices) if (!slot && !dq.dev) slot = &dq;
    if (slot) { slot->dev = dev; ++slot->live; }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!slot) { Log("SUB: more than %d devices with queues - this one isn't watched", SUB_MAX_DEVICES); return; }
    QueueWatch* w = new QueueWatch(dev);
    if (SUCCEEDED(q->SetPrivateDataInterface(QUEUE_WATCH_GUID, w))) w->Release();   // the queue holds it now
    else
    {
        delete w;   // never armed; take back its count
        AcquireSRWLockExclusive(&g_sub.lock);
        if (slot->dev == dev && slot->live > 0 && --slot->live == 0) slot->dev = NULL;
        ReleaseSRWLockExclusive(&g_sub.lock);
        Log("SUB: could not watch a queue - the pools stay on its device until the game closes");
    }
}

// Hands back a pool's empty blocks: near the budget (SUB_GIVE_ABOVE), or any
// time the fix is off, when the game's new memory is being made the normal
// way on top of the pools. Heaps are released outside the lock.
static void SubGiveBack(SubPool& p)
{
    bool off = !g_sub.on, tight = false;
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (MemoryInfo(p.type == D3D12_HEAP_TYPE_DEFAULT, m) && m.Budget)
        tight = m.CurrentUsage > (UINT64)(m.Budget * SUB_GIVE_ABOVE);
    if (!off && !tight) return;
    ID3D12Heap* heaps[SUB_MAX_BLOCKS];
    int n = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    for (LONG i = 0; i < p.count; )
    {
        SubBlock* b = p.blocks[i];
        if (b->freePages != b->pages) { ++i; continue; }
        heaps[n++] = b->heap;
        InterlockedAdd64(&p.totalPages, -(LONG64)b->pages);
        InterlockedAdd64(&p.freePages, -(LONG64)b->pages);
        delete[] b->bits; delete b;
        for (LONG k = i; k + 1 < p.count; ++k) p.blocks[k] = p.blocks[k + 1];
        p.blocks[p.count - 1] = NULL;
        InterlockedDecrement(&p.count);
        if (tight && !off) break;   // near the budget: one at a time, a second apart
    }
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!n) return;
    for (int i = 0; i < n; ++i) heaps[i]->Release();
    InterlockedAdd(&g_sub.givenBack, n);
    char vram[160];
    VramText(vram, sizeof(vram));
    Log2("SUB: %s gave back %d empty block%s (%llu MB, %s) | %s", p.name, n, n == 1 ? "" : "s",
        (unsigned long long)(n * (p.blockBytes >> 20)), off ? "the fix is off" : "near the memory budget", vram);
}

// Blocks whose wanted priority changed since it was set (resources freed): set
// now. Only blocks the game has set a priority in are ever touched.
static PFN_SRP o_SetResidencyPriority;
static void SubPrioSync()
{
    if (!o_SetResidencyPriority) return;
    ID3D12Pageable* heaps[64];
    D3D12_RESIDENCY_PRIORITY pr[64];
    int n = 0;
    AcquireSRWLockExclusive(&g_sub.lock);
    ID3D12Device* dev = g_sub.dev;
    for (SubPool& p : g_sub.pools)
        for (LONG i = 0; i < p.count && n < 64; ++i)
        {
            SubBlock* b = p.blocks[i];
            UINT want = SubPrioWanted(b);
            if (!b->heap || !b->applied || want == b->applied) continue;
            b->applied = want;
            b->heap->AddRef();
            heaps[n] = b->heap; pr[n++] = (D3D12_RESIDENCY_PRIORITY)want;
        }
    if (dev && n) dev->AddRef();
    ReleaseSRWLockExclusive(&g_sub.lock);
    if (!n) return;
    if (dev) { o_SetResidencyPriority(dev, n, heaps, pr); dev->Release(); }
    for (int i = 0; i < n; ++i) heaps[i]->Release();
    InterlockedAdd(&g_sub.prioChanged, n);
}

static DWORD WINAPI SubGrowThread(LPVOID)
{
    for (;;)
    {
        WaitForSingleObject(g_sub.growEvent, 1000);
        OpenAdapter();
        if (SubBudgetRoom(g_sub.pools[POOL_DEFAULT])) g_sub.heldLogged = false;   // room again: say so next time
        for (int i = 0; i < POOL_COUNT; ++i) SubGiveBack(g_sub.pools[i]);
        SubPrioSync();
        for (int i = 0; i < POOL_COUNT; ++i)
        {
            SubPool& p = g_sub.pools[i];
            while (g_sub.on && g_sub.dev && p.count < p.maxBlocks && !(g_pt.v && g_pt.v->noGrower) &&   // dev: not while retired
                   p.freePages < (LONG64)(p.blockBytes / SUB_PAGE))
                if (!SubGrow(p, "ahead of need")) break;
        }
    }
}

// Held by the placed resource as private data; D3D12 releases it when it
// destroys the resource, and the pages go back to the pool then.
struct SubTracker final : IUnknown
{
    volatile LONG ref = 1;
    SubSlot       slot;
    UINT          priority = 0;   // the residency priority the game set on the resource (0: never)
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (riid == __uuidof(IUnknown)) { *pp = this; AddRef(); return S_OK; }
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0)
        {
            SubFree(slot, priority);
            InterlockedDecrement(&g_sub.live);
            delete this;
        }
        return (ULONG)r;
    }
};

// The shape the game's stutter is made of (see the header): the pool it
// goes to, or NULL to stay committed. DEFAULT takes buffers and textures
// with no render target or depth flags (placed ones of those need explicit
// initialization the game may not do), and no texture the GPU writes itself
// (UAV) unless [Advanced] SuballocateGpuWrittenTextures: such a texture can be
// compressed, and in reused memory its compression data can be an earlier
// resource's leftovers. GPU-written buffers have no compression data, so they
// are taken. UPLOAD and READBACK take plain buffers.
static SubPool* SubEligible(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                            const D3D12_RESOURCE_DESC* rd, const D3D12_CLEAR_VALUE* cv, void** pp,
                            UINT64& bytes)
{
    if (!g_sub.on || !g_sub.tierOk || !pp || !hp || !rd || cv) return NULL;
    if (hp->CreationNodeMask > 1 || hp->VisibleNodeMask > 1) return NULL;
    if (hf != D3D12_HEAP_FLAG_CREATE_NOT_ZEROED) return NULL;
    if (rd->SampleDesc.Count != 1 || rd->Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) return NULL;
    if (d != g_sub.dev && !SubAdopt(d)) return NULL;   // pools live on one device at a time
    SubPool* p = NULL;
    switch (hp->Type)
    {
    case D3D12_HEAP_TYPE_DEFAULT:
        if (rd->Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) return NULL;
        if ((rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && rd->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            !g_cfg.subGpuTextures)
            return NULL;
        if (g_pt.v && !(g_pt.v->kinds & (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : 2))) return NULL;
        if (g_pt.v && g_pt.v->noUav && (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return NULL;
        p = &g_sub.pools[POOL_DEFAULT];
        break;
    case D3D12_HEAP_TYPE_UPLOAD:
    case D3D12_HEAP_TYPE_READBACK:
        if (rd->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || rd->Flags) return NULL;
        p = &g_sub.pools[hp->Type == D3D12_HEAP_TYPE_UPLOAD ? POOL_UPLOAD : POOL_READBACK];
        break;
    default:
        return NULL;   // CUSTOM, GPU_UPLOAD: left as the game made them
    }
    if (p->maxBlocks <= 0) return NULL;
    D3D12_RESOURCE_ALLOCATION_INFO ai = d->GetResourceAllocationInfo(0, 1, rd);
    if (ai.SizeInBytes == UINT64_MAX || ai.SizeInBytes == 0) return NULL;
    if (ai.SizeInBytes > p->maxResource || ai.Alignment > SUB_PAGE) return NULL;
    bytes = ai.SizeInBytes;
    return p;
}

// The placed resource exists: tie its pages to its lifetime. On failure the
// resource is released before its pages are, so they are never reused live.
static bool SubAttach(void** pp, const SubSlot& slot)
{
    ID3D12Object* obj = NULL;
    SubTracker* t = new SubTracker;
    t->slot = slot;
    HRESULT hr = ((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&obj));
    if (SUCCEEDED(hr))
    {
        hr = obj->SetPrivateDataInterface(SUB_TRACKER_GUID, t);
        obj->Release();
    }
    if (FAILED(hr))
    {
        ((IUnknown*)*pp)->Release();
        *pp = NULL;
        t->Release();   // frees the pages, now that nothing uses them
        return false;
    }
    InterlockedIncrement(&g_sub.live);
    InterlockedIncrement(&g_sub.made);
    t->Release();       // the resource holds the only reference now
    return true;
}

// One attempt for every committed variant: place(heap, offset) does the
// variant's own placed call. False = take the committed path as usual.
template <class F>
static bool SubTry(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                   const D3D12_RESOURCE_DESC* rd, const D3D12_CLEAR_VALUE* cv, void** pp,
                   UINT64& bytes, HRESULT& hr, F place)
{
    SubPool* pool = SubEligible(d, hp, hf, rd, cv, pp, bytes);
    if (!pool) return false;
    SubSlot slot;
    ID3D12Heap* heap = NULL;
    if (!SubAlloc(*pool, bytes, slot, heap)) { InterlockedIncrement(&g_sub.fellBack); return false; }
    hr = place(heap, (UINT64)slot.first * SUB_PAGE);
    heap->Release();   // a placed resource holds its heap itself
    if (FAILED(hr) || !*pp)
    {
        SubFree(slot);
        InterlockedIncrement(&g_sub.fellBack);
        return false;
    }
    if (!SubAttach(pp, slot)) { InterlockedIncrement(&g_sub.fellBack); return false; }
    return true;
}

// [Advanced] FakeVramMB (testing): a big card made small, to reproduce the
// low-memory crash at home. At setup the card is filled with 256 MB heaps
// until about FakeVramMB of the budget is left for the game, and they are set
// to the top residency priority, so when the game runs over, Windows moves the
// game's memory out rather than the filler - as on a small card. Kept until
// the game closes.
static volatile LONG g_fakeDone = 0;   // FillVram has run (the texture pool waits for it)
static UINT64 g_fakeFill = 0;          // its bytes: the game's budget is the card's less these
static void FillVram(ID3D12Device* dev)
{
    if (g_cfg.fakeVramMB <= 0) return;
    OpenAdapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    UINT64 leave = (UINT64)g_cfg.fakeVramMB << 20, step = 256ull << 20;
    if (!MemoryInfo(true, m) || m.Budget <= m.CurrentUsage + leave)
    {
        Log("FAKE VRAM: not filled (no budget numbers, or less than %d MB free already)", g_cfg.fakeVramMB);
        InterlockedExchange(&g_fakeDone, 1);
        return;
    }
    int want = (int)((m.Budget - m.CurrentUsage - leave) / step), made = 0;
    ID3D12Pageable** heaps = new ID3D12Pageable*[want > 0 ? want : 1];
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = step;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    for (; made < want; ++made)
    {
        ID3D12Heap* h = NULL;
        if (FAILED(o_CH ? o_CH(dev, &hd, IID_PPV_ARGS(&h)) : dev->CreateHeap(&hd, IID_PPV_ARGS(&h))) || !h) break;
        h->SetName(L"Ishimura Patch FakeVramMB filler");
        heaps[made] = h;   // kept: released when the game closes
    }
    ID3D12Device1* d1 = NULL;
    bool top = false;
    if (made && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
    {
        D3D12_RESIDENCY_PRIORITY* pr = new D3D12_RESIDENCY_PRIORITY[made];
        for (int i = 0; i < made; ++i) pr[i] = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
        top = SUCCEEDED(d1->SetResidencyPriority(made, heaps, pr));
        delete[] pr;
        d1->Release();
    }
    delete[] heaps;
    g_fakeFill = (UINT64)made * step;
    InterlockedExchange(&g_fakeDone, 1);
    char vram[160];
    VramText(vram, sizeof(vram));
    Log("FAKE VRAM: filled %d x 256 MB (%d MB)%s - about %d MB left for the game | %s", made, made * 256,
        top ? " at top residency priority" : " (priority not set)", g_cfg.fakeVramMB, vram);
}

static void SubPrewarm(ID3D12Device* dev)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
    bool tier = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) &&
                o.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2;
    g_sub.tierOk = tier;
    if (!tier)
    {
        Log("setup: suballocation UNAVAILABLE (resource heap tier %d; needs 2) - the game runs as shipped", (int)o.ResourceHeapTier);
        return;
    }
    SubSetupPools();
    // The caller holds dev for the prewarm; afterwards the blocks' heaps hold
    // it. With no block made, the pools wait to adopt it once the game's queues
    // are up (SubAdopt), rather than point at a device nothing of ours holds.
    AcquireSRWLockExclusive(&g_sub.lock);
    g_sub.dev = dev;
    ReleaseSRWLockExclusive(&g_sub.lock);
    LONGLONG t0 = Now();
    int blocks = 0;
    for (int i = 0; i < POOL_COUNT; ++i)
        for (int k = 0; k < g_sub.pools[i].prewarm; ++k, ++blocks)
            if (!SubGrow(g_sub.pools[i], NULL)) break;
    if (!blocks)
    {
        AcquireSRWLockExclusive(&g_sub.lock);
        g_sub.dev = NULL;
        ReleaseSRWLockExclusive(&g_sub.lock);
    }
    double ms = Ms(Now() - t0);
    g_sub.growEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, SubGrowThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    InterlockedExchange(&g_sub.on, g_cfg.suballocate);
    char sum[256];
    SubSummary(sum, sizeof(sum));
    Log("setup: suballocation %s | prewarmed in %.1f ms: %s | resources up to %d KB (host pools %d KB) | caps %d MB / %d MB",
        g_sub.on ? "ON" : "off (ToggleKey switches it)", ms, sum,
        (int)(g_sub.pools[POOL_DEFAULT].maxResource / 1024), (int)(g_sub.pools[POOL_UPLOAD].maxResource / 1024),
        g_cfg.maxPoolMB, g_cfg.maxHostPoolMB);
    if (g_pt.v) { dev->AddRef(); if ((t = CreateThread(NULL, 0, PoolTestTimer, dev, 0, NULL))) CloseHandle(t); else dev->Release(); }
}

static HRESULT STDMETHODCALLTYPE h_CCR(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (o_CPR && SubTry(d, hp, hf, rd, cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR(d, h, off, rd, st, NULL, riid, pp); }))
    { Finish(s, K_SUB, hr, bytes, hp, hf, rd, 0); return hr; }
    hr = o_CCR(d, hp, hf, rd, st, cv, riid, pp);
    Finish(s, K_COMMITTED, hr, ResourceBytes(d, rd), hp, hf, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR1(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR && SubTry(d, hp, hf, rd, cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR(d, h, off, rd, st, NULL, riid, pp); }))
    { Finish(s, K_SUB1, hr, bytes, hp, hf, rd, 0); return hr; }
    hr = o_CCR1(d, hp, hf, rd, st, cv, ps, riid, pp);
    Finish(s, K_COMMITTED1, hr, ResourceBytes(d, rd), hp, hf, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR2(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC1* rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR1 && SubTry(d, hp, hf, DESC(rd), cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR1(d, h, off, rd, st, NULL, riid, pp); }))
    { Finish(s, K_SUB2, hr, bytes, hp, hf, DESC(rd), 0); return hr; }
    hr = o_CCR2(d, hp, hf, rd, st, cv, ps, riid, pp);
    Finish(s, K_COMMITTED2, hr, ResourceBytes(d, DESC(rd)), hp, hf, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CCR3(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
    const D3D12_RESOURCE_DESC1* rd, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv,
    ID3D12ProtectedResourceSession* ps, UINT32 nf, const DXGI_FORMAT* fmts, REFIID riid, void** pp)
{
    CallScope s;
    UINT64 bytes = 0; HRESULT hr;
    if (!ps && o_CPR2 && SubTry(d, hp, hf, DESC(rd), cv, pp, bytes, hr,
            [&](ID3D12Heap* h, UINT64 off) { return o_CPR2(d, h, off, rd, lay, NULL, nf, fmts, riid, pp); }))
    { Finish(s, K_SUB3, hr, bytes, hp, hf, DESC(rd), 0); return hr; }
    hr = o_CCR3(d, hp, hf, rd, lay, cv, ps, nf, fmts, riid, pp);
    Finish(s, K_COMMITTED3, hr, ResourceBytes(d, DESC(rd)), hp, hf, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CH(ID3D12Device* d, const D3D12_HEAP_DESC* hd, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CH(d, hd, riid, pp);
    Finish(s, K_HEAP, hr, hd ? hd->SizeInBytes : 0, hd ? &hd->Properties : NULL, hd ? hd->Flags : 0, NULL, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CH1(ID3D12Device* d, const D3D12_HEAP_DESC* hd,
    ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CH1(d, hd, ps, riid, pp);
    Finish(s, K_HEAP1, hr, hd ? hd->SizeInBytes : 0, hd ? &hd->Properties : NULL, hd ? hd->Flags : 0, NULL, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* rd,
    D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CPR(d, h, off, rd, st, cv, riid, pp);
    Finish(s, K_PLACED, hr, ResourceBytes(d, rd), NULL, 0, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR1(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* rd,
    D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CPR1(d, h, off, rd, st, cv, riid, pp);
    Finish(s, K_PLACED1, hr, ResourceBytes(d, DESC(rd)), NULL, 0, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CPR2(ID3D12Device* d, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* rd,
    D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv, UINT32 nf, const DXGI_FORMAT* fmts, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CPR2(d, h, off, rd, lay, cv, nf, fmts, riid, pp);
    Finish(s, K_PLACED2, hr, ResourceBytes(d, DESC(rd)), NULL, 0, DESC(rd), 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st,
    const D3D12_CLEAR_VALUE* cv, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR(d, rd, st, cv, riid, pp);
    Finish(s, K_RESERVED, hr, 0, NULL, 0, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR1(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES st,
    const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR1(d, rd, st, cv, ps, riid, pp);
    Finish(s, K_RESERVED1, hr, 0, NULL, 0, rd, 0);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CRR2(ID3D12Device* d, const D3D12_RESOURCE_DESC* rd, D3D12_BARRIER_LAYOUT lay,
    const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf, const DXGI_FORMAT* fmts,
    REFIID riid, void** pp)
{
    CallScope s;
    HRESULT hr = o_CRR2(d, rd, lay, cv, ps, nf, fmts, riid, pp);
    Finish(s, K_RESERVED2, hr, 0, NULL, 0, rd, 0);
    return hr;
}
// The pool test: counts the game's residency calls on pooled resources and, in
// the variant that says so, leaves those out (keep: the list to pass on, n its
// length; free it after). Pooled = carries our tracker.
static bool PtPooled(ID3D12Pageable* o)
{
    UINT size = 0;
    return o && SUCCEEDED(o->GetPrivateData(SUB_TRACKER_GUID, &size, NULL));
}
static ID3D12Pageable* const* PtResidency(UINT& n, ID3D12Pageable* const* objs, ID3D12Pageable**& keep)
{
    keep = NULL;
    if (!g_pt.v || !objs) return objs;
    UINT pooled = 0;
    for (UINT i = 0; i < n; ++i) if (PtPooled(objs[i])) ++pooled;
    if (!pooled) return objs;
    InterlockedAdd(&g_pt.residencyPooled, (LONG)pooled);
    if (!g_pt.v->skipResidency || !(keep = (ID3D12Pageable**)malloc(n * sizeof(*keep)))) return objs;
    UINT k = 0;
    for (UINT i = 0; i < n; ++i)
        if (!PtPooled(objs[i])) keep[k++] = objs[i];
    n = k;
    return keep;
}
static HRESULT STDMETHODCALLTYPE h_MakeResident(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    HRESULT hr = n2 || !n ? o_MakeResident(d, n2, use) : S_OK;
    free(keep);
    Finish(s, K_MAKERESIDENT, hr, 0, NULL, 0, NULL, n);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Evict(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    HRESULT hr = n2 || !n ? o_Evict(d, n2, use) : S_OK;
    free(keep);
    Finish(s, K_EVICT, hr, 0, NULL, 0, NULL, n);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Enqueue(ID3D12Device* d, D3D12_RESIDENCY_FLAGS f, UINT n,
    ID3D12Pageable* const* objs, ID3D12Fence* fence, UINT64 value)
{
    CallScope s;
    ID3D12Pageable** keep;
    UINT n2 = n;
    ID3D12Pageable* const* use = PtResidency(n2, objs, keep);
    // all of them left out: nothing to page in, so the fence is signalled at once
    HRESULT hr = n2 || !n ? o_Enqueue(d, f, n2, use, fence, value) : fence ? fence->Signal(value) : S_OK;
    free(keep);
    Finish(s, K_ENQUEUE, hr, 0, NULL, (UINT32)f, NULL, n);
    return hr;
}

// Residency priority: D3D12 takes it only for heaps and committed resources -
// for a placed one it's an invalid call and the device is removed. The game
// sets priorities when the card runs short of memory, on resources it made
// committed, and the pools made some of them placed: the low-memory crash
// (DXGI_ERROR_INVALID_CALL on 8 GB cards; found with the D3D12 debug layer,
// 10-27). So each pooled resource's priority is remembered (its tracker) and
// its block's heap gets the highest of its residents' (SubPrioWanted), up and
// back down; the rest pass as asked.
// The game's priority calls: how many, and the time the mod's own bookkeeping adds to them (handhelds make
// ~1,300-4,000 a second all session, Q34) - D3D12's own time in the call is left out.
static void ModuleOf(const void* addr, char* out, size_t outSize, UINT_PTR* base);
static volatile LONG g_prioCalls = 0, g_prioFailed = 0, g_prioFailedEver = 0;
static volatile LONGLONG g_prioOwnTicks = 0;
static thread_local LONGLONG t_srpInner = 0;
static HRESULT SrpOrig(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs, const D3D12_RESIDENCY_PRIORITY* pr)
{
    LONGLONG t0 = Now();
    HRESULT hr = o_SetResidencyPriority(d, n, objs, pr);
    t_srpInner += Now() - t0;
    return hr;
}
static HRESULT SrpBody(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs, const D3D12_RESIDENCY_PRIORITY* pr)
{
    if (!objs || !pr || !n) return SrpOrig(d, n, objs, pr);
    UINT pooled = 0;
    for (UINT i = 0; i < n; ++i) if (PtPooled(objs[i])) ++pooled;
    InterlockedAdd(&g_sub.prioOthers, (LONG)(n - pooled));
    if (!pooled) return SrpOrig(d, n, objs, pr);
    ID3D12Pageable** keep = (ID3D12Pageable**)malloc(n * sizeof(*keep));
    D3D12_RESIDENCY_PRIORITY* keepPr = (D3D12_RESIDENCY_PRIORITY*)malloc(n * sizeof(*keepPr));
    ID3D12Pageable** heaps = (ID3D12Pageable**)malloc(n * sizeof(*heaps));
    D3D12_RESIDENCY_PRIORITY* heapPr = (D3D12_RESIDENCY_PRIORITY*)malloc(n * sizeof(*heapPr));
    if (!keep || !keepPr || !heaps || !heapPr)
    {
        free(keep); free(keepPr); free(heaps); free(heapPr);
        return S_OK;   // nothing to do it with: dropping it beats removing the device
    }
    UINT k = 0, h = 0;
    for (UINT i = 0; i < n; ++i)
    {
        IUnknown* u = NULL;
        UINT size = sizeof(u);
        if (!objs[i] || FAILED(objs[i]->GetPrivateData(SUB_TRACKER_GUID, &size, &u)) || !u)
        {
            keep[k] = objs[i]; keepPr[k++] = pr[i];
            continue;
        }
        SubTracker* t = static_cast<SubTracker*>(u);
        SubBlock* b = t->slot.block;
        InterlockedIncrement(&g_sub.prioAsked[SubPrioLevel((UINT)pr[i])]);
        AcquireSRWLockExclusive(&g_sub.lock);
        SubPrioCount(b, t->priority, -1);
        t->priority = (UINT)pr[i];
        SubPrioCount(b, t->priority, 1);
        UINT want = SubPrioWanted(b);
        if (b->heap && want != (b->applied ? b->applied : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL))
        {
            // the same heap twice in one call: the later entry overwrites the earlier (they get the same value)
            b->applied = want;
            b->heap->AddRef();   // released below, after the call
            heaps[h] = b->heap; heapPr[h++] = (D3D12_RESIDENCY_PRIORITY)want;
        }
        else if (!b->applied) b->applied = want;   // from now on the block follows its residents
        ReleaseSRWLockExclusive(&g_sub.lock);
        u->Release();
    }
    HRESULT hr = k ? SrpOrig(d, k, keep, keepPr) : S_OK;
    if (h) SrpOrig(d, h, heaps, heapPr);
    for (UINT i = 0; i < h; ++i) heaps[i]->Release();
    InterlockedAdd(&g_sub.prioChanged, (LONG)h);
    if (InterlockedAdd(&g_sub.priorityMoved, (LONG)pooled) == (LONG)pooled)
        Log2("SUB: the game set residency priorities on pooled resources - their blocks follow them (%u now, %u blocks changed)", pooled, h);
    free(keep); free(keepPr); free(heaps); free(heapPr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_SetResidencyPriority(ID3D12Device* d, UINT n, ID3D12Pageable* const* objs,
                                                        const D3D12_RESIDENCY_PRIORITY* pr)
{
    LONGLONG t0 = Now();
    t_srpInner = 0;
    HRESULT hr = SrpBody(d, n, objs, pr);
    // A failed call on memory that isn't the mod's goes back as success. With this hook in place some of these calls
    // come back E_INVALIDARG (cause unknown), and XeSS frame generation won't start on that: createSwapChain fails with
    // E_ACCESSDENIED (neuencho, RX 9070 XT, I15; test builds 11-02: 8 starts, every other form of the hook crashes). A
    // priority is only a hint to Windows, so nothing is lost. Calls with pooled resources in them keep their result.
    if (hr == E_INVALIDARG && objs)
    {
        bool ours = false;
        for (UINT i = 0; i < n; ++i) if (PtPooled(objs[i])) { ours = true; break; }
        if (!ours)
        {
            InterlockedIncrement(&g_prioFailed);
            if (InterlockedIncrement(&g_prioFailedEver) == 1)
            {
                char mod[MAX_PATH] = "?"; UINT_PTR base = 0;
                void* ret = _ReturnAddress();
                ModuleOf(ret, mod, sizeof(mod), &base);
                Log("PRIORITY: a call from %s+0x%llX failed (E_INVALIDARG) on memory that isn't the mod's - reported to the caller as OK, and from here on",
                    strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)ret - base));
            }
            hr = S_OK;
        }
    }
    InterlockedIncrement(&g_prioCalls);
    InterlockedAdd64(&g_prioOwnTicks, Now() - t0 - t_srpInner);
    return hr;
}

// ----------------------------------------------------------------------------
// The kernel wait (MinHook): D3D12's residency fence wait goes through here
// ----------------------------------------------------------------------------
typedef LONG (APIENTRY* PFN_KMTWAIT)(const void*);
static PFN_KMTWAIT o_KmtWait;
static LONG APIENTRY h_KmtWait(const void* args)
{
    LONGLONG t0 = Now();
    LONG r = o_KmtWait(args);
    LONGLONG dt = Now() - t0;
    t_waitTicks += dt;
    if (!t_inCreate) InterlockedAdd64(&g_frame.otherWaitTicks, dt);
    return r;
}

// ----------------------------------------------------------------------------
// Code hooks (MinHook) are installed under a lock shared by name with other
// tools that take it too (FrameScope does), one per process: two hookers
// working on the same function at the same moment can cut each other out.
// An owner that died mid-install hands it over abandoned, which still
// counts; the wait is bounded so a stuck holder can't stop the game.
// ----------------------------------------------------------------------------
struct HookLock
{
    HANDLE mutex = NULL;
    HookLock()
    {
        char name[64];
        _snprintf_s(name, sizeof(name), _TRUNCATE, "Local\\D3D12HookInstall-%lu", GetCurrentProcessId());
        mutex = CreateMutexA(NULL, FALSE, name);
        DWORD r = mutex ? WaitForSingleObject(mutex, 5000) : WAIT_FAILED;
        if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED)
        {
            Log("hooks: install lock %s - installing anyway", r == WAIT_TIMEOUT ? "busy for 5 s" : "unavailable");
            if (mutex) CloseHandle(mutex);
            mutex = NULL;
        }
    }
    ~HookLock()
    {
        if (!mutex) return;
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    HookLock(const HookLock&) = delete;
    HookLock& operator=(const HookLock&) = delete;
};

// ----------------------------------------------------------------------------
// Vtable patching: the original is stored before the entry is swapped, so a
// call racing the patch reaches either the original or a ready detour.
// ----------------------------------------------------------------------------
static bool PatchSlot(void** vt, int idx, void* detour, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[idx];
    InterlockedExchangePointer(&vt[idx], detour);
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return true;
}

static void ModuleOf(const void* addr, char* out, size_t outSize, UINT_PTR* base)
{
    HMODULE m = NULL;
    out[0] = 0; *base = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &m) && m)
    {
        GetModuleFileNameA(m, out, (DWORD)outSize);
        *base = (UINT_PTR)m;
    }
}

static void FileVersion(const char* path, char* out, size_t outSize)
{
    _snprintf_s(out, outSize, _TRUNCATE, "?");
    DWORD h = 0, n = GetFileVersionInfoSizeA(path, &h);
    if (!n) return;
    void* buf = malloc(n);
    if (!buf) return;
    VS_FIXEDFILEINFO* fi = NULL; UINT len = 0;
    if (GetFileVersionInfoA(path, 0, n, buf) && VerQueryValueA(buf, "\\", (void**)&fi, &len) && fi)
        _snprintf_s(out, outSize, _TRUNCATE, "%u.%u.%u.%u",
                    HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                    HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    free(buf);
}

// ----------------------------------------------------------------------------
// Frames: Present / Present1 on the swap chain's vtable
// ----------------------------------------------------------------------------
typedef HRESULT (STDMETHODCALLTYPE* PFN_PRESENT)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* PFN_PRESENT1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
static PFN_PRESENT  o_Present;
static PFN_PRESENT1 o_Present1;
static thread_local int t_inPresent = 0;

struct Stats
{
    LONGLONG windowStart = 0, last = 0;
    LONG     frames = 0, hitches = 0, creates = 0, psos = 0;
    double   frameMs = 0, worstMs = 0, mb = 0, createMs = 0, waitMs = 0, psoMs = 0, psoLongest = 0;
};
static Stats g_stats;   // touched by the presenting thread only

static void NoteFrame(LONGLONG end, double ms);   // crash info, below
static void OnFrame()
{
    LONGLONG now = Now();
    if (!g_stats.last)
    {
        g_stats.last = g_stats.windowStart = now;
        for (int c = 0; c < C_COUNT; ++c) InterlockedExchange(&g_frame.count[c], 0);
        InterlockedExchange64(&g_frame.createTicks, 0); InterlockedExchange64(&g_frame.waitTicks, 0);
        InterlockedExchange64(&g_frame.otherWaitTicks, 0); InterlockedExchange64(&g_frame.bytes, 0);
        InterlockedExchange(&g_pso.frameCount, 0); InterlockedExchange64(&g_pso.frameTicks, 0);
        InterlockedExchange64(&g_pso.frameLongest, 0);
        return;
    }
    LONGLONG ft = now - g_stats.last;
    g_stats.last = now;

    LONG cnt[C_COUNT], creates = 0;
    for (int c = 0; c < C_COUNT; ++c) { cnt[c] = InterlockedExchange(&g_frame.count[c], 0); creates += cnt[c]; }
    LONGLONG ct = InterlockedExchange64(&g_frame.createTicks, 0);
    LONGLONG wt = InterlockedExchange64(&g_frame.waitTicks, 0);
    LONGLONG ot = InterlockedExchange64(&g_frame.otherWaitTicks, 0);
    LONGLONG by = InterlockedExchange64(&g_frame.bytes, 0);
    LONG psos = InterlockedExchange(&g_pso.frameCount, 0);
    double psoMs = Ms(InterlockedExchange64(&g_pso.frameTicks, 0));
    double psoLongest = Ms(InterlockedExchange64(&g_pso.frameLongest, 0));

    // the three threads that spent longest in create calls this frame
    struct Top { int slot; LONGLONG ticks, wait; LONG n; } top[3] = { {-1,0,0,0}, {-1,0,0,0}, {-1,0,0,0} };
    LONG ns = g_slotCount; if (ns > MAX_SLOTS) ns = MAX_SLOTS;
    for (int i = 0; i < ns; ++i)
    {
        LONGLONG t = InterlockedExchange64(&g_slots[i].createTicks, 0);
        LONGLONG w = InterlockedExchange64(&g_slots[i].waitTicks, 0);
        LONG n = InterlockedExchange(&g_slots[i].creates, 0);
        for (int k = 0; k < 3; ++k)
            if (t > top[k].ticks)
            {
                for (int j = 2; j > k; --j) top[j] = top[j - 1];
                top[k].slot = i; top[k].ticks = t; top[k].wait = w; top[k].n = n;
                break;
            }
    }

    double ms = Ms(ft);
    bool hitch = ms >= g_cfg.hitchMs;
    NoteFrame(now, ms);
    g_stats.frames++; g_stats.frameMs += ms; if (ms > g_stats.worstMs) g_stats.worstMs = ms;
    g_stats.creates += creates; g_stats.mb += by / 1048576.0;
    g_stats.createMs += Ms(ct); g_stats.waitMs += Ms(wt);
    g_stats.psos += psos; g_stats.psoMs += psoMs; if (psoLongest > g_stats.psoLongest) g_stats.psoLongest = psoLongest;
    if (hitch) g_stats.hitches++;

    if (g_cfg.logging >= 3 && g_ring)
    {
        LONG64 idx;
        Event* e = RingClaim(idx);
        e->qpc = now - ft; e->dur = ft; e->wait = wt; e->extra = ot; e->bytes = (UINT64)by;
        e->width = (UINT64)ct; e->tid = GetCurrentThreadId(); e->slot = -1; e->kind = K_FRAME;
        e->count = (UINT32)creates; e->hr = S_OK;
        RingPublish(e, idx);
    }

    if (hitch && g_cfg.logging >= 2)
    {
        char tops[256]; int p = 0; tops[0] = 0;
        for (int k = 0; k < 3 && top[k].slot >= 0; ++k)
            p += _snprintf_s(tops + p, sizeof(tops) - p, _TRUNCATE, "%s%s %.1f ms/%ld (wait %.1f)",
                             k ? ", " : "", g_slots[top[k].slot].name, Ms(top[k].ticks), top[k].n, Ms(top[k].wait));
        Log2("HITCH %.1f ms | creates %ld (committed %ld, sub %ld, heap %ld, placed %ld, reserved %ld, residency %ld) %.1f MB"
            " | thread-ms in creates %.1f (residency wait %.1f) | other KMT waits %.1f | pipelines %ld %.1f ms (longest %.1f)"
            " | fix %s | top: %s | ends at %.1f ms",
            ms, creates, cnt[C_COMMITTED], cnt[C_SUB], cnt[C_HEAP], cnt[C_PLACED], cnt[C_RESERVED], cnt[C_RESIDENCY],
            by / 1048576.0, Ms(ct), Ms(wt), Ms(ot), psos, psoMs, psoLongest, g_sub.on ? "on" : "off", tops[0] ? tops : "-",
            Ms(now - g_qpc0));
    }

    if (Ms(now - g_stats.windowStart) >= 30000.0)
    {
        char vram[160];
        VramText(vram, sizeof(vram));
        Log2("STATS %.0f s: %ld frames, avg %.2f ms, worst %.1f ms, hitches %ld | creates %ld (%.1f/frame) %.1f MB"
            " | thread-ms in creates %.1f (residency wait %.1f) | pipelines %ld %.1f ms (longest %.1f)"
            " | command allocators made: direct %ld, compute %ld, copy %ld | %s",
            Ms(now - g_stats.windowStart) / 1000.0, g_stats.frames, g_stats.frameMs / (g_stats.frames ? g_stats.frames : 1),
            g_stats.worstMs, g_stats.hitches, g_stats.creates,
            g_stats.creates / (double)(g_stats.frames ? g_stats.frames : 1), g_stats.mb, g_stats.createMs, g_stats.waitMs,
            g_stats.psos, g_stats.psoMs, g_stats.psoLongest, g_pso.allocators[D3D12_COMMAND_LIST_TYPE_DIRECT],
            g_pso.allocators[D3D12_COMMAND_LIST_TYPE_COMPUTE], g_pso.allocators[D3D12_COMMAND_LIST_TYPE_COPY], vram);
        if (g_sub.tierOk)
        {
            char sum[256];
            SubSummary(sum, sizeof(sum));
            Log2("SUB fix %s | %s | %ld live, %ld made, %ld fell back (%ld at a pool cap), %ld block failures"
                " | growth held at the memory budget %ld times, %ld empty blocks given back",
                g_sub.on ? "on" : "off", sum, g_sub.live, g_sub.made, g_sub.fellBack, g_sub.capped, g_sub.heapFails,
                g_sub.budgetHeld, g_sub.givenBack);
            LONG asked = 0;
            for (int i = 0; i < 5; ++i) asked += g_sub.prioAsked[i];
            if (asked || g_sub.prioOthers || g_sub.prioChanged || g_prioCalls)
            {
                double mb[5] = {};   // the blocks' memory by the priority their heap has now
                AcquireSRWLockShared(&g_sub.lock);
                for (const SubPool& p : g_sub.pools)
                    for (LONG i = 0; i < p.count; ++i)
                        mb[SubPrioLevel(p.blocks[i]->applied ? p.blocks[i]->applied : (UINT)D3D12_RESIDENCY_PRIORITY_NORMAL)] +=
                            p.blocks[i]->pages * (double)SUB_PAGE / 1048576.0;
                ReleaseSRWLockShared(&g_sub.lock);
                long calls = (long)InterlockedExchange(&g_prioCalls, 0);
                Log2("PRIORITY 30 s: the game set %ld on pooled resources (minimum %ld, low %ld, normal %ld, high %ld, maximum %ld), "
                     "%ld on others | blocks changed %ld times | blocks now: minimum %.0f MB, low %.0f, normal %.0f, high %.0f, maximum %.0f"
                     " | %ld call%s, %.2f ms of the mod's own bookkeeping in them, %ld failed and reported as OK",
                     asked, g_sub.prioAsked[0], g_sub.prioAsked[1], g_sub.prioAsked[2], g_sub.prioAsked[3], g_sub.prioAsked[4],
                     g_sub.prioOthers, g_sub.prioChanged, mb[0], mb[1], mb[2], mb[3], mb[4],
                     calls, calls == 1 ? "" : "s", Ms(InterlockedExchange64(&g_prioOwnTicks, 0)), (long)InterlockedExchange(&g_prioFailed, 0));
                for (int i = 0; i < 5; ++i) InterlockedExchange(&g_sub.prioAsked[i], 0);
                InterlockedExchange(&g_sub.prioOthers, 0);
                InterlockedExchange(&g_sub.prioChanged, 0);
            }
        }
        LONGLONG keepLast = g_stats.last;
        g_stats = Stats();
        g_stats.last = keepLast; g_stats.windowStart = now;
    }
}

// ----------------------------------------------------------------------------
// The frame limiter ([FrameRate] MaxFps, the Mouse Fix design). PresentMon at
// the lift (10/19): the frames that reach the screen late are GPU frames,
// 7.5 ms of GPU work against 5.3 normally, while the frames that are late on
// the CPU side are hidden by the frame queue. At a 163 fps cap a frame has
// 6.13 ms and the GPU's 90th percentile is already 6.17, so the extra work a
// streaming boundary brings has nowhere to go. A lower cap gives the GPU that
// headroom. The wait happens right after Present returns, so the next frame
// starts (and reads input) after it; a high-resolution waitable timer carries
// most of the wait and a spin the last half millisecond. It only ever
// lengthens frames, and keeps an even cadence: a frame that runs late resets
// the schedule instead of letting the next ones rush to catch up.
// ----------------------------------------------------------------------------
struct FrameLimiter
{
    LONGLONG last = 0;          // when the last frame was released (QPC), 0 = unset
    HANDLE   timer = NULL;
    bool     timerTried = false;
};
static FrameLimiter g_lim;

static void LimitFrame()
{
    int fps = g_cfg.maxFps;
    if (fps <= 0) { g_lim.last = 0; return; }
    LONGLONG period = g_qpcFreq / fps;
    LONGLONG now = Now();
    LONGLONG due = g_lim.last + period;
    if (g_lim.last && now < due)
    {
        if (!g_lim.timerTried)
        {
            g_lim.timerTried = true;
            g_lim.timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        }
        LONGLONG spin = g_qpcFreq / 2000;   // the last 0.5 ms
        LONGLONG sleepTicks = due - now - spin;
        if (sleepTicks > 0)
        {
            LONGLONG hns = sleepTicks * 10000000 / g_qpcFreq;   // 100 ns units
            if (g_lim.timer)
            {
                LARGE_INTEGER rel; rel.QuadPart = -hns;
                if (SetWaitableTimerEx(g_lim.timer, &rel, 0, NULL, NULL, NULL, 0))
                    WaitForSingleObject(g_lim.timer, INFINITE);
            }
            else Sleep((DWORD)(hns / 10000));
        }
        while (Now() < due) YieldProcessor();
        now = due;
    }
    // keep the cadence while on time; after a late frame, start afresh from now
    g_lim.last = (g_lim.last && now - due < period) ? due : Now();
}

// The size of the picture the game presents (the output resolution: an
// upscaler renders below it), logged at the start and whenever it changes.
// Checked every 120 frames; GetDesc is a read of the swap chain's own state.
static void NoteDisplay(IDXGISwapChain* sc)
{
    static UINT frames = 0, w = 0, h = 0;
    if (frames++ % 120) return;
    DXGI_SWAP_CHAIN_DESC d = {};
    if (FAILED(sc->GetDesc(&d)) || (d.BufferDesc.Width == w && d.BufferDesc.Height == h)) return;
    w = d.BufferDesc.Width; h = d.BufferDesc.Height;
    BOOL full = FALSE;
    sc->GetFullscreenState(&full, NULL);
    Log("display: %ux%u, %s", w, h, full ? "exclusive fullscreen" : "windowed or borderless");
}

// The Present watchdog (QueueStatsThread): frames reach the mod through these two hooks; some logs stop counting
// them while the game keeps drawing (Q5/Q6). Counted here, with who called Present last.
static volatile LONG g_presentCalls = 0, g_submitsAll = 0;
static void* volatile g_lastPresentCaller = NULL;
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    InterlockedIncrement(&g_presentCalls);
    g_lastPresentCaller = _ReturnAddress();
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { OnFrame(); NoteDisplay(sc); }
    HRESULT hr = o_Present(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) LimitFrame();
    --t_inPresent;
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    InterlockedIncrement(&g_presentCalls);
    g_lastPresentCaller = _ReturnAddress();
    if (!t_inPresent++ && !(flags & DXGI_PRESENT_TEST)) { OnFrame(); NoteDisplay(sc); }
    HRESULT hr = o_Present1(sc, sync, flags, pp);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) CrashSeen(hr);
    if (t_inPresent == 1 && !(flags & DXGI_PRESENT_TEST)) LimitFrame();
    --t_inPresent;
    return hr;
}

// Every swap chain of the same class shares one vtable, so a throwaway 8x8
// one on a hidden window shows where Present lives. The code there is
// hooked (MinHook), not the vtable slot: overlays hook Present too, and a
// slot two hooks keep re-patching can end up with each one's "original"
// pointing at the other - the 0.1.0 first build overflowed the stack on the
// game's first Present that way (10/18, Steam overlay loaded). Hooks on the
// code chain one after another whatever order they go in.
// ----------------------------------------------------------------------------
// The data read cap ([Advanced] DataReadMBs). At a streaming boundary the engine
// decompresses the new area's bundles as jobs on the same 14 worker threads
// the frame needs (~7.3 cores of work against 4.9 normally, ETW 10/19), and
// the settings that would spread that work are read once at startup. This
// caps how fast the game's .cas archives are read instead, so the chunks
// arrive over more frames and their decompression is queued over more frames
// too. It is the measured mechanism behind installing the game on a slow
// drive, applied after the drive so nothing else is slowed.
//
// A read is only ever DELAYED: nothing is buffered, copied or reordered, and
// the original call is made with every argument unchanged, so the data the
// game receives cannot differ. 0 = off (the hook passes everything straight
// through). The rate is live: it is read per call.
// ----------------------------------------------------------------------------
struct IoStatusLite { union { LONG Status; PVOID Pointer; }; ULONG_PTR Information; };
typedef LONG (NTAPI* PFN_NtReadFile)(HANDLE, HANDLE, PVOID, PVOID, IoStatusLite*, PVOID, ULONG,
                                     LARGE_INTEGER*, ULONG*);
static PFN_NtReadFile o_NtReadFile = NULL;

static const int  THROTTLE_MIN_BYTES = 32 * 1024;   // metadata reads are left alone
static const int  THROTTLE_MAX_SLEEP = 25;          // ms, per read

static volatile LONGLONG g_thNextFree = 0;
static volatile LONGLONG g_thReads = 0, g_thBytes = 0, g_thDelayTicks = 0, g_thPassed = 0;
static __declspec(thread) int t_inReadHook = 0;

// Asked per read, not cached: a closed handle's value is reused, and a stale
// answer slowed an unrelated file in the out-of-game test (10/19). Only reads
// of at least THROTTLE_MIN_BYTES ask, so the cost is bounded.
static bool CasHandle(HANDLE h)
{
    char path[MAX_PATH];
    DWORD n = GetFinalPathNameByHandleA(h, path, MAX_PATH, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    return n > 4 && n < MAX_PATH && !_stricmp(path + n - 4, ".cas");
}

static LONG NTAPI h_NtReadFile(HANDLE file, HANDLE event, PVOID apc, PVOID apcCtx, IoStatusLite* iosb,
                               PVOID buffer, ULONG length, LARGE_INTEGER* offset, ULONG* key)
{
    int rate = g_cfg.dataReadMBs;
    if (rate > 0 && length >= THROTTLE_MIN_BYTES && !t_inReadHook)
    {
        ++t_inReadHook;                     // GetFinalPathNameByHandle must not re-enter
        bool cas = CasHandle(file);
        --t_inReadHook;
        if (cas)
        {
            // one shared schedule: each read is owed length/rate of wall time
            LONGLONG need = (LONGLONG)((double)length / (rate * 1048576.0) * (double)g_qpcFreq);
            LONGLONG start, now;
            for (;;)
            {
                now = Now();
                LONGLONG cur = g_thNextFree;
                start = cur > now ? cur : now;
                if (InterlockedCompareExchange64(&g_thNextFree, start + need, cur) == cur) break;
            }
            double ms = Ms(start - now);
            // Sleep rounds up to a whole millisecond, so ask for half a one
            // less; the schedule is cumulative, so the rest is made up on the
            // reads that follow.
            if (ms > 1.0)
            {
                if (ms > THROTTLE_MAX_SLEEP) ms = THROTTLE_MAX_SLEEP;
                Sleep((DWORD)(ms - 0.5));
                InterlockedAdd64(&g_thDelayTicks, start - now);
            }
            InterlockedIncrement64(&g_thReads);
            InterlockedAdd64(&g_thBytes, length);
        }
        else InterlockedIncrement64(&g_thPassed);
    }
    return o_NtReadFile(file, event, apc, apcCtx, iosb, buffer, length, offset, key);
}

// Expires the handle classifications and reports what the cap did.
static DWORD WINAPI ThrottleThread(LPVOID)
{
    LONGLONG reads = 0, bytes = 0, delay = 0;
    for (int tick = 0;; ++tick)
    {
        Sleep(5000);
        if (!g_cfg.dataReadMBs) continue;
        LONGLONG r = g_thReads, b = g_thBytes, d = g_thDelayTicks;
        if (r == reads) continue;
        Log2("THROTTLE at %.0f s: %lld MB of game data in %lld reads in the last 5 s, %.0f ms of waiting"
            " (cap %d MB/s); %lld larger reads of other files passed straight through",
            Ms(Now() - g_qpc0) / 1000.0, (b - bytes) >> 20, r - reads, Ms(d - delay), g_cfg.dataReadMBs, g_thPassed);
        reads = r; bytes = b; delay = d;
    }
}

// ----------------------------------------------------------------------------
// Reflex. The game runs NVIDIA Reflex through Streamline 1.3, which loads its
// plugins from the game folder (sl.reflex.dll among them). The game asks for
// low-latency mode 0, off (slSetFeatureConstants, logged by 0.3.2-dev, 10/19),
// but with sl.reflex.dll loaded the frames are still paced by a Reflex sleep
// each frame and the queue of finished frames stays empty, so small hitches
// reach the screen. Without it (lift A/B, 20 passes each, the file renamed):
// long frames on screen 7.0 -> 3.1 per pass, render-to-present latency
// 4.6 -> 5.1 ms, no other change seen. With [Reflex] Reflex = 0 the mod turns
// down the request to load sl.reflex.dll (ntdll!LdrLoadDll, the call every
// LoadLibrary variant ends in), the same as the file being absent; the file
// on disk is not touched.
// ----------------------------------------------------------------------------
struct UnicodeString { USHORT Length, MaximumLength; PWSTR Buffer; };
typedef LONG (NTAPI* PFN_LdrLoadDll)(PWSTR path, PULONG flags, UnicodeString* name, PVOID* handle);
static PFN_LdrLoadDll o_LdrLoadDll = NULL;

static bool IsReflexPlugin(const UnicodeString* name)
{
    static const wchar_t want[] = L"sl.reflex.dll";
    const size_t wl = sizeof(want) / sizeof(wchar_t) - 1;
    if (!name || !name->Buffer) return false;
    size_t n = name->Length / sizeof(wchar_t);
    if (n < wl) return false;
    const wchar_t* tail = name->Buffer + n - wl;
    if (n > wl && tail[-1] != L'\\' && tail[-1] != L'/') return false;
    return _wcsnicmp(tail, want, wl) == 0;
}

static LONG NTAPI h_LdrLoadDll(PWSTR path, PULONG flags, UnicodeString* name, PVOID* handle)
{
    if (!g_cfg.reflex && IsReflexPlugin(name))
    {
        static volatile LONG told = 0;
        if (!InterlockedExchange(&told, 1))
            Log("REFLEX: sl.reflex.dll not loaded ([Reflex] Reflex = 0), %.0f ms after the mod loaded", Ms(Now() - g_qpc0));
        if (handle) *handle = NULL;
        return (LONG)0xC0000135;   // STATUS_DLL_NOT_FOUND, as with the file absent
    }
    return o_LdrLoadDll(path, flags, name, handle);
}

static DWORD WINAPI PresentHookThread(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    const char* fail = NULL;
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_files.module;
    wc.lpszClassName = "ishimurapatch_probe";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "", WS_POPUP, 0, 0, 8, 8, NULL, NULL, g_files.module, NULL);
    ID3D12CommandQueue* q = NULL;
    IDXGIFactory2* fac = NULL;
    IDXGISwapChain1* sc = NULL;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    PFN_CreateDXGIFactory2 pCreate = (PFN_CreateDXGIFactory2)GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory2");
    t_probeQueue = true;   // goes through the queue hook, but isn't one of the game's
    HRESULT madeQueue = hwnd ? dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)) : E_FAIL;
    t_probeQueue = false;
    if (!hwnd) fail = "probe window";
    else if (FAILED(madeQueue)) fail = "probe command queue";
    else if (!pCreate || FAILED(pCreate(0, IID_PPV_ARGS(&fac)))) fail = "DXGI factory";
    else
    {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 8; sd.Height = 8; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(fac->CreateSwapChainForHwnd(q, hwnd, &sd, NULL, NULL, &sc))) fail = "probe swap chain";
    }
    if (!fail)
    {
        void** vt = *(void***)sc;
        struct { int idx; void* det; void** orig; const char* name; } fns[] = {
            { VT_Present,  (void*)h_Present,  (void**)&o_Present,  "Present" },
            { VT_Present1, (void*)h_Present1, (void**)&o_Present1, "Present1" },
        };
        HookLock lock;
        for (auto& f : fns)
        {
            void* target = vt[f.idx];
            MH_STATUS s = MH_CreateHook(target, f.det, f.orig);
            if (s == MH_OK) s = MH_EnableHook(target);
            char mod[MAX_PATH]; UINT_PTR base;
            ModuleOf(target, mod, sizeof(mod), &base);
            Log("setup: %s %s (code at %s+0x%llX%s)", f.name, s == MH_OK ? "hooked" : MH_StatusToString(s),
                strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)target - base),
                _stricmp(strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, "dxgi.dll") ? "; the slot was already redirected" : "");
        }
    }
    else Log("setup: Present hook NOT INSTALLED (%s failed) - no frame timing; PresentMon still lines up by QPC", fail);
    FillVram(dev);
    SubPrewarm(dev);
    if (sc) sc->Release();
    if (fac) fac->Release();
    if (q) q->Release();
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, g_files.module);
    dev->Release();
    return 0;
}

// ----------------------------------------------------------------------------
// [Engine] settings: once the game has its device (config parsed, settings
// objects built), each "Class.Field = value" is resolved (frostbite.h finds
// the live objects by shape) and written, retrying for two minutes while the
// objects appear. Then every 2 s each is checked and restored if the engine
// changed it back (logged; a setting restored 50 times is given up on).
// The list is live: a saved ini adds, changes or takes out settings within a
// second, and a setting taken out gets the game's own value back (each
// object's value from before our first write).
// Lift A/B, 10/18: with [Fix] on, ForceLoadStreamingImmediate = 0 took the
// worst frame per pass from 14.5-20.5 ms to 11.5-12.5 ms over five passes
// each; a 1 ms ForceLoadStreamingImmediateQuantumMs instead spiked to 22.9,
// and splitting mesh streaming work over 4 frames made no real difference.
// ----------------------------------------------------------------------------
static bool DeviceReady();   // the game's D3D12 device has been found (below)

// The [Engine] list lives in g_cfg; a live reload replaces it under this
// section and raises the flag, and EngineThread works out what changed.
static LazyCs        g_engineCs;
static volatile LONG g_engineDirty = 1;     // the boot list counts as a change
static HANDLE        g_engineWake = NULL;   // set by a reload, so it's seen at once

struct EngineSlot
{
    SettingRef r;
    bool resolved;
    int  tries, restored;
    int  addedTick;
};

static bool SameSetting(const SettingRef& r, const char* cls, const char* fld)
{
    return !strcmp(r.cls, cls) && !strcmp(r.fld, fld);
}

// The texture pool on small cards. The game sizes its texture pool
// (TextureStreamingSettings.PoolSize) from the card it detects: 3000000 on a
// 24 GB 4090. Near the memory budget the pools' blocks are held resident and
// the game drops to a slideshow; with ~6 GB left, 1800000 cured it (10/27,
// bench/lowmem-tuning.md R4: fewer hitches than the base game in the same
// squeeze). So with [Fix] on and no PoolSize line in [Engine], the pool is
// capped by the game's budget: 300 per MB up to 6 GB (R4's ratio), then
// rising to 3000000 at 8 GB, where the game's own value passed (S8a; 2100000
// at 6 GB played no better than 1800000, blind A/B 10/28). Only ever lowered,
// so cards over ~8 GB keep the game's value.
// The budget moves: other programs (OBS, a browser) take memory while the game
// runs - Nahte's 10 GB 3080 went from 9283 MB at launch to about 7000 and hung
// over it (0.3.11). So the budget is watched every second and the cap follows
// it down (the game honours a new PoolSize the next time it streams, 10/28),
// never up within a session. And the lowest budget is remembered per card in
// ishimurapatch_memory.txt, so the next launch starts with the pool that fits:
//   [Memory] Card, LowMB (0 = none yet), Hold (sessions left before it may relax)
//   [Last session] LowMB, Minutes, CrashedOver
// Only while the game is the active window, from 30 s in (the launch reading
// is high), and only falls of 512 MB or more (smaller ones are noise).
// A low counts once the budget has stayed at or under it for 30 s (a moment's
// dip doesn't hold the next launches back); a crash over the budget counts the
// lowest second and holds that low for two sessions. A session of 10+ minutes
// that stayed above LowMB moves it halfway up to its low, at the next launch.
static const char  POOL_CLS[] = "TextureStreamingSettings", POOL_FLD[] = "PoolSize";
static const int   POOL_LOW_MB = 6000, POOL_LOW = 1800000, POOL_HIGH_MB = 8000, POOL_HIGH = 3000000;
static const int   POOL_DIP_MB = 512;       // a fall smaller than this is noise: it neither lowers the cap nor is remembered
static const int   POOL_START_S = 30;       // seconds in the game before the budget is read as settled
static const int   POOL_HOLD_S = 30;        // a low is remembered once the budget has stayed there this long
static const int   POOL_RELAX_MIN = 10;     // minutes a session needs before its low may relax the remembered one
static const int   POOL_SETTLE_S = 5;       // after the game is the active window again, seconds before the budget counts
static volatile LONG g_autoPool = 0;

static struct
{
    LazyCs cs;
    int lowMB, hold;               // remembered (the file's [Memory])
    int basisMB;                   // the budget the cap is set from
    int sessLow, sessLowNow;       // this session: the low held for 30 s, the lowest second
    int ring[POOL_HOLD_S], seen;   // the last 30 s of budget
    int activeFor;                 // seconds the game has been the active window (-1: not active)
    int settleFor, refMB;          // active seconds counted toward the settled budget; that budget (0 until then)
    LONGLONG t0;
} g_pm;

static int PoolCap(int mb)
{
    if (mb <= POOL_LOW_MB) return mb * (POOL_LOW / POOL_LOW_MB);
    return POOL_LOW + (int)((long long)(mb - POOL_LOW_MB) * (POOL_HIGH - POOL_LOW) / (POOL_HIGH_MB - POOL_LOW_MB));
}

// The game's budget in MB (the card's less FakeVramMB's filler), or 0 until
// the numbers are in (the adapter opens about a second after the game makes
// its device; with FakeVramMB, once the filler is made).
static int BudgetMB()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!g_adapter || (g_cfg.fakeVramMB > 0 && !g_fakeDone) || !MemoryInfo(true, m) || m.Budget <= g_fakeFill) return 0;
    return (int)((m.Budget - g_fakeFill) >> 20);
}

// The card as the file names it; a FakeVramMB test is a card of its own.
static void PoolCard(char* out, size_t n)
{
    if (g_cfg.fakeVramMB > 0) _snprintf_s(out, n, _TRUNCATE, "%s (FakeVramMB %d)", g_cardName, g_cfg.fakeVramMB);
    else strncpy_s(out, n, g_cardName, _TRUNCATE);
}

static void PoolSave(bool crashedOver)
{
    const char* p = g_files.memPath;
    if (!p[0]) return;
    char card[224], v[16];
    PoolCard(card, sizeof(card));
    int minutes = g_pm.t0 ? (int)((Now() - g_pm.t0) / (g_qpcFreq * 60)) : 0;
    WritePrivateProfileStringA("Memory", "Card", card, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.lowMB);   WritePrivateProfileStringA("Memory", "LowMB", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.hold);    WritePrivateProfileStringA("Memory", "Hold", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", g_pm.sessLow); WritePrivateProfileStringA("Last session", "LowMB", v, p);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", minutes);      WritePrivateProfileStringA("Last session", "Minutes", v, p);
    WritePrivateProfileStringA("Last session", "CrashedOver", crashedOver ? "1" : "0", p);
}

// At launch: the file's low for this card, after weighing the last session.
static void PoolRecall()
{
    const char* p = g_files.memPath;
    char card[224], had[224] = "";
    PoolCard(card, sizeof(card));
    if (p[0]) GetPrivateProfileStringA("Memory", "Card", "", had, sizeof(had), p);
    if (strcmp(had, card))
    {
        if (had[0]) Log("TEXTURE POOL: a different card than last time (%s) - nothing remembered", had);
        g_pm.lowMB = g_pm.hold = 0;
    }
    else
    {
        g_pm.lowMB = GetPrivateProfileIntA("Memory", "LowMB", 0, p);
        g_pm.hold = GetPrivateProfileIntA("Memory", "Hold", 0, p);
        int last = GetPrivateProfileIntA("Last session", "LowMB", 0, p);
        int minutes = GetPrivateProfileIntA("Last session", "Minutes", 0, p);
        bool crashed = GetPrivateProfileIntA("Last session", "CrashedOver", 0, p) != 0;
        if (g_pm.lowMB > 0 && last > g_pm.lowMB && minutes >= POOL_RELAX_MIN && !crashed)
        {
            if (g_pm.hold > 0)
            {
                --g_pm.hold;
                Log("TEXTURE POOL: last session (%d min) stayed above %d MB, but a crash over the budget holds it (%d more)", minutes, g_pm.lowMB, g_pm.hold);
            }
            else
            {
                int was = g_pm.lowMB;
                g_pm.lowMB += (last - was) / 2;
                Log("TEXTURE POOL: last session (%d min) stayed above %d MB (low %d) - remembered low relaxed to %d MB", minutes, was, last, g_pm.lowMB);
            }
        }
    }
    g_pm.t0 = Now();
    PoolSave(false);
}

// The cap, or 0 until the card's numbers are in. The first call sets it from
// the budget or the remembered low, whichever is lower.
static int AutoPoolSize()
{
    if (g_autoPool) return g_autoPool;
    int mb = BudgetMB();
    if (mb <= 0) return 0;
    EnsureCs(g_pm.cs);
    EnterCriticalSection(&g_pm.cs.cs);
    if (!g_autoPool)
    {
        PoolRecall();
        g_pm.basisMB = g_pm.lowMB > 0 && g_pm.lowMB < mb ? g_pm.lowMB : mb;
        g_pm.sessLowNow = mb;
        char low[32] = "none";
        if (g_pm.lowMB > 0) _snprintf_s(low, sizeof(low), _TRUNCATE, "%d MB", g_pm.lowMB);
        Log("TEXTURE POOL: %d MB budget%s, remembered low %s - the game's %s.%s capped at %d", mb,
            g_cfg.fakeVramMB > 0 ? " (FakeVramMB)" : "", low, POOL_CLS, POOL_FLD, PoolCap(g_pm.basisMB));
        InterlockedExchange(&g_autoPool, PoolCap(g_pm.basisMB));
    }
    LeaveCriticalSection(&g_pm.cs.cs);
    return g_autoPool;
}

// Every second while the cap applies: true when the budget fell far enough to
// lower it (EngineThread then writes the new value). Also keeps the remembered
// low and the session in the file (a new low at once, else once a minute).
static bool PoolWatch(int tick)
{
    int mb = BudgetMB();
    if (mb <= 0 || !g_autoPool) return false;
    EnterCriticalSection(&g_pm.cs.cs);
    bool lowered = false, save = tick % 60 == 0;
    if (mb < g_pm.sessLowNow) g_pm.sessLowNow = mb;
    // Only while the game is the active window, and a few seconds after it becomes so: alt-tabbed, other
    // programs draw and the game's budget shrinks for a moment (the user's 4090, 11-02: 8266 -> 7377 MB).
    // Something that keeps eating memory (OBS, a browser) is still there once the game is back.
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId())
    {
        if (g_pm.activeFor >= 0) Log("TEXTURE POOL: the game isn't the active window - budget changes ignored until it's back");
        g_pm.activeFor = -1;
        g_pm.seen = 0;   // the 30 s hold starts over once it's back
        if (save) PoolSave(false);
        LeaveCriticalSection(&g_pm.cs.cs);
        return false;
    }
    if (g_pm.activeFor < 0) Log("TEXTURE POOL: the game is the active window again - budget counts in %d s", POOL_SETTLE_S);
    if (g_pm.activeFor < POOL_SETTLE_S)
    {
        if (g_pm.activeFor < 0) g_pm.activeFor = 0;
        ++g_pm.activeFor;
        if (save) PoolSave(false);
        LeaveCriticalSection(&g_pm.cs.cs);
        return false;
    }
    // The budget at launch reads high: Windows takes ~500 MB more once the game's full-size window is up (the
    // user's 4090, 11-02: 8266 -> ~7840 MB in every session, before any play). So falls count from the budget
    // after POOL_START_S s in the game, and only POOL_DIP_MB or more (play itself drifts ~300 MB).
    if (!g_pm.refMB)
    {
        if (++g_pm.settleFor < POOL_START_S)
        {
            if (save) PoolSave(false);
            LeaveCriticalSection(&g_pm.cs.cs);
            return false;
        }
        g_pm.refMB = mb;
        if (mb < g_pm.basisMB) g_pm.basisMB = mb;   // the cap stays where it is; falls count from here
        g_pm.seen = 0;
        Log("TEXTURE POOL: budget settled at %d MB after %d s in the game - a fall of %d MB or more lowers the cap",
            mb, POOL_START_S, POOL_DIP_MB);
    }
    if (mb <= g_pm.basisMB - POOL_DIP_MB && PoolCap(mb) < g_autoPool)
    {
        Log("TEXTURE POOL: budget fell to %d MB - cap %ld -> %d", mb, g_autoPool, PoolCap(mb));
        g_pm.basisMB = mb;
        InterlockedExchange(&g_autoPool, PoolCap(mb));
        lowered = true;
    }
    g_pm.ring[g_pm.seen++ % POOL_HOLD_S] = mb;
    if (g_pm.seen >= POOL_HOLD_S)
    {
        int held = 0;
        for (int i = 0; i < POOL_HOLD_S; ++i) if (g_pm.ring[i] > held) held = g_pm.ring[i];
        if (!g_pm.sessLow || held < g_pm.sessLow)
        {
            g_pm.sessLow = held;
            int ref = g_pm.lowMB > 0 && g_pm.lowMB < g_pm.refMB ? g_pm.lowMB : g_pm.refMB;
            if (held <= ref - POOL_DIP_MB)
            {
                Log("TEXTURE POOL: budget at or under %d MB for %d s - remembered for the next launches", held, POOL_HOLD_S);
                g_pm.lowMB = held;
                save = true;
            }
        }
    }
    if (save) PoolSave(false);
    LeaveCriticalSection(&g_pm.cs.cs);
    return lowered;
}

// The crash file: a crash over the budget remembers the session's lowest
// second and holds it for two sessions.
static void PoolCrashed()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO m = {};
    if (!g_autoPool || !MemoryInfo(true, m) || m.CurrentUsage <= m.Budget) return;
    EnterCriticalSection(&g_pm.cs.cs);
    if (g_pm.sessLowNow > 0 && (!g_pm.lowMB || g_pm.sessLowNow < g_pm.lowMB)) g_pm.lowMB = g_pm.sessLowNow;
    g_pm.hold = 2;
    PoolSave(true);
    LeaveCriticalSection(&g_pm.cs.cs);
    Log("TEXTURE POOL: crashed over the budget - %d MB remembered, held for two sessions", g_pm.lowMB);
}

// Whether the cap applies to this [Engine] list: [Fix] on and no PoolSize line.
static bool AutoPoolWanted(const decltype(g_cfg.engine)& list, int n)
{
    if (!g_cfg.suballocate || !g_cfg.autoPool) return false;
    for (int i = 0; i < n; ++i) if (!strcmp(list[i].cls, POOL_CLS) && !strcmp(list[i].fld, POOL_FLD)) return false;
    return n < 16;
}

static DWORD WINAPI EngineThread(LPVOID)
{
    static EngineSlot slots[16], next[16];
    int n = 0;
    bool poolPending = false;   // the cap is wanted but the card's numbers aren't in yet
    for (int w = 0; w < 600 && !DeviceReady(); ++w) Sleep(100);
    Sleep(5000);
    ImgInit();
    for (int tick = 0;; ++tick)
    {
        if (InterlockedExchange(&g_engineDirty, 0))
        {
            decltype(g_cfg.engine) want;
            EnsureCs(g_engineCs);
            EnterCriticalSection(&g_engineCs.cs);
            int nw = g_cfg.nEngine;
            memcpy(want, g_cfg.engine, sizeof(want));
            LeaveCriticalSection(&g_engineCs.cs);
            poolPending = false;
            if (AutoPoolWanted(want, nw))
            {
                if (int cap = AutoPoolSize())
                {
                    auto& e = want[nw++];
                    strcpy_s(e.cls, sizeof(e.cls), POOL_CLS);
                    strcpy_s(e.fld, sizeof(e.fld), POOL_FLD);
                    _snprintf_s(e.val, sizeof(e.val), _TRUNCATE, "%d", cap);
                    e.cap = true;
                }
                else poolPending = true;
            }
            bool taken[16] = {};
            int nn = 0;
            for (int i = 0; i < nw; ++i)
            {
                EngineSlot& s = next[nn++];
                int j = 0;
                while (j < n && (taken[j] || !SameSetting(slots[j].r, want[i].cls, want[i].fld))) ++j;
                if (j < n)
                {
                    // kept: a new value is written at once; objects and originals stay
                    taken[j] = true;
                    s = slots[j];
                    s.r.cap = want[i].cap;
                    if (strcmp(s.r.val, want[i].val))
                    {
                        strncpy_s(s.r.val, sizeof(s.r.val), want[i].val, _TRUNCATE);
                        s.restored = 0;
                        Log2("ENGINE: %s.%s = %s (live)", s.r.cls, s.r.fld, s.r.val);
                        if (s.resolved && EncodeSetting(s.r)) ApplySetting(s.r, "ENGINE: set");
                    }
                    continue;
                }
                s = EngineSlot();
                strncpy_s(s.r.cls, sizeof(s.r.cls), want[i].cls, _TRUNCATE);
                strncpy_s(s.r.fld, sizeof(s.r.fld), want[i].fld, _TRUNCATE);
                strncpy_s(s.r.val, sizeof(s.r.val), want[i].val, _TRUNCATE);
                s.r.cap = want[i].cap;
                s.addedTick = tick;
                if (tick) Log2("ENGINE: %s.%s = %s added (live)", s.r.cls, s.r.fld, s.r.val);
            }
            for (int j = 0; j < n; ++j)
            {
                if (taken[j]) continue;
                bool ours = SettingWritten(slots[j].r);
                Log2("ENGINE: %s.%s taken out (live)%s", slots[j].r.cls, slots[j].r.fld,
                    ours ? " - the game's own value goes back" : " - it was never changed");
                if (ours) PutBackSetting(slots[j].r, "ENGINE: put back");
            }
            memcpy(slots, next, sizeof(slots));
            n = nn;
        }
        if (poolPending && AutoPoolSize()) InterlockedExchange(&g_engineDirty, 1);   // added next tick
        if (!poolPending && g_autoPool && PoolWatch(tick)) InterlockedExchange(&g_engineDirty, 1);   // lowered: written next tick
        for (int i = 0; i < n; ++i)
        {
            EngineSlot& s = slots[i];
            int age = tick - s.addedTick;
            if (!s.resolved)
            {
                // objects can appear late: every 5 s for two minutes
                if (s.tries >= 24 || age % 5) continue;
                bool last = ++s.tries == 24;
                if (ResolveSetting(s.r, "ENGINE", !last))
                {
                    s.resolved = true;
                    if (ApplySetting(s.r, "ENGINE: set") == 0 && !s.r.cap) Log("ENGINE: %s.%s already %s", s.r.cls, s.r.fld, s.r.val);
                }
                else if (last || !s.r.width)   // !width: no such class, field or writable type
                {
                    s.tries = 24;
                    Log("ENGINE: %s.%s NOT applied - the game keeps its own value", s.r.cls, s.r.fld);
                }
                continue;
            }
            // kept: the engine may write its own value back
            if (age % 2 || s.restored >= 50) continue;
            int done = ApplySetting(s.r, "ENGINE: restored");
            if (done < 0)
            {
                Log("ENGINE: %s.%s object no longer readable - finding it again", s.r.cls, s.r.fld);
                if (ResolveSetting(s.r, "ENGINE")) ApplySetting(s.r, "ENGINE: set");
                continue;
            }
            if (done > 0 && ++s.restored >= 50)
                Log("ENGINE: %s.%s keeps being reset by the game - no longer enforced", s.r.cls, s.r.fld);
        }
        WaitForSingleObject(g_engineWake, 1000);
    }
}

// Some engine settings are read once, while the engine starts (the loader's
// FlurryLoaderSettings.MaxAsyncIoReads: a live write changed nothing, 10/19),
// so [Engine] is also enforced from the moment the mod loads: find the objects
// as soon as they exist, then rewrite any value the engine's config sets over
// ours, every millisecond for the first minute (logged with times). After
// that EngineThread keeps them as usual.
static DWORD WINAPI EarlyEngineThread(LPVOID)
{
    static SettingRef refs[16];
    int n = g_cfg.nEngine;
    bool found[16] = {}, failed[16] = {}, haveRec[16] = {};
    for (int i = 0; i < n; ++i)
    {
        refs[i] = SettingRef();
        strncpy_s(refs[i].cls, sizeof(refs[i].cls), g_cfg.engine[i].cls, _TRUNCATE);
        strncpy_s(refs[i].fld, sizeof(refs[i].fld), g_cfg.engine[i].fld, _TRUNCATE);
        strncpy_s(refs[i].val, sizeof(refs[i].val), g_cfg.engine[i].val, _TRUNCATE);
    }
    if (AutoPoolWanted(g_cfg.engine, n))
    {
        // the texture pool cap: its value comes once the card's numbers are in
        refs[n] = SettingRef();
        strcpy_s(refs[n].cls, sizeof(refs[n].cls), POOL_CLS);
        strcpy_s(refs[n].fld, sizeof(refs[n].fld), POOL_FLD);
        refs[n++].cap = true;
    }
    ImgInit();
    LONGLONG t0 = Now(), until = t0 + g_qpcFreq * 60;
    int rewrites[16] = {}, scans[16] = {};
    LONGLONG lastScan[16] = {};
    while (Now() < until)
    {
        bool searching = false;
        for (int i = 0; i < n; ++i)
        {
            if (failed[i]) continue;
            if (refs[i].cap && (!refs[i].val[0] || atoi(refs[i].val) > g_autoPool))
            {
                int cap = AutoPoolSize();
                if (!cap) continue;
                _snprintf_s(refs[i].val, sizeof(refs[i].val), _TRUNCATE, "%d", cap);
                if (found[i]) EncodeSetting(refs[i]);   // lowered since: the new value from now on
            }
            if (!found[i])
            {
                searching = true;
                if (!haveRec[i])
                {
                    if (!(haveRec[i] = FindTypeRecord(refs[i].cls) != NULL)) continue;   // type info not filled in yet
                    Log("EARLY: %s type info readable at %.0f ms", refs[i].cls, Ms(Now() - g_qpc0));
                }
                LONGLONG s0 = Now();
                bool ok = ResolveSetting(refs[i], "EARLY", true);
                if (++scans[i] <= 3 || ok)
                    Log("EARLY: %s scan %d took %.0f ms (%s)", refs[i].cls, scans[i], Ms(Now() - s0), ok ? "found" : "not yet");
                if (!ok)
                {
                    if (!refs[i].width && refs[i].type[0]) failed[i] = true;   // a type we don't write
                    continue;
                }
                found[i] = true;
                Log("EARLY: %s.%s found %d object%s %.0f ms after the mod loaded", refs[i].cls, refs[i].fld, refs[i].k,
                    refs[i].k == 1 ? "" : "s", Ms(Now() - g_qpc0));
            }
            // more copies can appear later (Dx12DisplaySettings: one at 0.3 s, the
            // one the game uses after that, 10/19): look again 4x a second
            if (refs[i].k < 4 && Now() - lastScan[i] > g_qpcFreq / 4 && Now() - t0 < g_qpcFreq * 30)
            {
                lastScan[i] = Now();
                SettingRef more = refs[i];
                if (ResolveSetting(more, "EARLY", true) && more.k > refs[i].k)
                {
                    Log("EARLY: %s.%s now %d objects (%.0f ms)", refs[i].cls, refs[i].fld, more.k, Ms(Now() - g_qpc0));
                    refs[i] = more;
                }
            }
            int done = ApplySetting(refs[i], "EARLY: set");
            if (done > 0 && ++rewrites[i] <= 20)
                Log("EARLY: %s.%s written at %.1f ms", refs[i].cls, refs[i].fld, Ms(Now() - g_qpc0));
            if (done < 0) found[i] = false;
        }
        Sleep(searching ? 5 : 1);
    }
    for (int i = 0; i < n; ++i)
    {
        Log("EARLY: %s.%s %s, %d write%s in the first minute", refs[i].cls, refs[i].fld,
            found[i] ? "kept" : "never found", rewrites[i], rewrites[i] == 1 ? "" : "s");
        if (refs[i].cap && !found[i] && !rewrites[i])
            Log("TEXTURE POOL: NOT applied - the game's %s.%s was never found, so the cap above didn't take effect", refs[i].cls, refs[i].fld);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// The development probe: ishimurapatch_probe.dll beside the .asi holds
// reverse-engineering code that changes often (now: the settings inspector,
// see probe.cpp). This thread watches the file; each new version is copied
// to %TEMP%, loaded, run once (ProbeRun) and unloaded, so a probe runs in
// the live game without a restart. [Advanced] Probe = 1 turns it on.
// ----------------------------------------------------------------------------
struct ProbeApi
{
    void (*log)(const char* line);
    LONGLONG qpcFreq;
};
typedef void (*PFN_ProbeRun)(const ProbeApi*);
static void ProbeLog(const char* line) { Log("%s", line); }

static DWORD WINAPI ProbeWatchThread(LPVOID)
{
    char src[MAX_PATH];
    strncpy_s(src, sizeof(src), g_files.logPath, _TRUNCATE);
    char* slash = strrchr(src, '\\');
    if (!slash) return 0;
    strcpy_s(slash + 1, src + sizeof(src) - slash - 1, "ishimurapatch_probe.dll");
    Sleep(20000);   // past the boot-time config parse
    FILETIME last = {};
    int gen = 0;
    for (;; Sleep(1000))
    {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExA(src, GetFileExInfoStandard, &fa) || !CompareFileTime(&fa.ftLastWriteTime, &last)) continue;
        Sleep(500);   // let whoever is writing it finish
        if (!GetFileAttributesExA(src, GetFileExInfoStandard, &fa)) continue;
        last = fa.ftLastWriteTime;
        char dst[MAX_PATH];
        GetTempPathA(MAX_PATH, dst);
        char name[64];
        _snprintf_s(name, sizeof(name), _TRUNCATE, "ishimurapatch_probe_%lu_%d.dll", GetCurrentProcessId(), ++gen);
        strcat_s(dst, sizeof(dst), name);
        if (!CopyFileA(src, dst, FALSE)) { Log("PROBE: copy FAILED (%lu)", GetLastError()); continue; }
        HMODULE h = LoadLibraryA(dst);
        PFN_ProbeRun run = h ? (PFN_ProbeRun)GetProcAddress(h, "ProbeRun") : NULL;
        Log("PROBE: generation %d %s", gen, run ? "loaded, running" : "could not be loaded");
        LONGLONG t0 = Now();
        if (run)
        {
            ProbeApi api = { ProbeLog, g_qpcFreq };
            run(&api);
        }
        if (h) FreeLibrary(h);
        DeleteFileA(dst);
        Log("PROBE: generation %d finished in %.0f ms, unloaded", gen, Ms(Now() - t0));
    }
}

// ----------------------------------------------------------------------------
// The device: found when the game creates it, or created by us if the game
// beat the hook (D3D12 returns the one device per adapter either way).
// ----------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_D3D12CreateDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
static PFN_D3D12CreateDevice o_D3D12CreateDevice;      // the d3d12.dll the mod's LoadLibrary found
static PFN_D3D12CreateDevice o_D3D12CreateDeviceSys;   // Windows' own, when that was a replacement (I16)
static volatile LONG g_foreignCalls = 0;               // calls the replacement's export saw
static volatile LONG g_devicePatched = 0;
static bool DeviceReady() { return g_devicePatched != 0; }

// ----------------------------------------------------------------------------
// GPU queues (diagnostic). ETW at the lift (10/19): with the same submission
// rate, the three main render contexts' work took 0.62 ms per packet at the
// boundary against 0.12 in quiet play, while one other context went from 30
// to 88 submissions a second. Which queues those are, and whether one waits on
// another, is not in the trace. So every command queue the game creates is
// logged (type, priority), and ExecuteCommandLists, Signal and Wait are counted
// per queue; a QUEUES line every half second gives each queue's submissions, command
// lists and GPU-side waits, and which queue's fence each wait was for.
// The queue methods are hooked on their code (MinHook), as Present is: overlays
// patch command queue vtables too.
// ----------------------------------------------------------------------------
static const int MAX_QUEUES = 16;
struct QueueInfo
{
    void*         q;
    int           type, prio;
    volatile LONG submits, lists, signals, waits;
    volatile LONG waitOn[MAX_QUEUES + 1];   // waits per signalling queue (last = unknown)
};
static QueueInfo     g_queues[MAX_QUEUES];
static volatile LONG g_nQueues = 0;
static volatile LONG g_queueHooks = 0;

// fence -> the queue that signalled it last (a small open table)
struct FenceOwner { void* fence; volatile LONG queue; };
static FenceOwner g_fences[256];

typedef HRESULT (STDMETHODCALLTYPE* PFN_CreateCommandQueue)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CreateCommandQueue1)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, REFIID, void**);
typedef void    (STDMETHODCALLTYPE* PFN_ExecuteCommandLists)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_QueueFence)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
static PFN_CreateCommandQueue  o_CreateCommandQueue = NULL;
static PFN_CreateCommandQueue1 o_CreateCommandQueue1 = NULL;
static PFN_ExecuteCommandLists o_ExecuteCommandLists = NULL;
static PFN_QueueFence          o_Signal = NULL, o_Wait = NULL;

static int QueueIndex(void* q)
{
    LONG n = g_nQueues; if (n > MAX_QUEUES) n = MAX_QUEUES;
    for (int i = 0; i < n; ++i) if (g_queues[i].q == q) return i;
    return -1;
}

static FenceOwner* FenceSlot(void* fence, bool add)
{
    UINT64 h = ((UINT64)fence >> 4) * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 256; ++i)
    {
        FenceOwner& f = g_fences[(h + i) & 255];
        if (f.fence == fence) return &f;
        if (!f.fence)
        {
            if (!add) return NULL;
            if (InterlockedCompareExchangePointer((void* volatile*)&f.fence, fence, NULL) == NULL) { f.queue = -1; return &f; }
            if (f.fence == fence) return &f;
        }
    }
    return NULL;
}

static void STDMETHODCALLTYPE h_ExecuteCommandLists(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    int i = QueueIndex(q);
    InterlockedIncrement(&g_submitsAll);
    if (i >= 0) { InterlockedIncrement(&g_queues[i].submits); InterlockedAdd(&g_queues[i].lists, (LONG)n); }
    o_ExecuteCommandLists(q, n, lists);
}

static HRESULT STDMETHODCALLTYPE h_Signal(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v)
{
    int i = QueueIndex(q);
    if (i >= 0)
    {
        InterlockedIncrement(&g_queues[i].signals);
        if (FenceOwner* f = FenceSlot(fence, true)) InterlockedExchange(&f->queue, i);
    }
    return o_Signal(q, fence, v);
}

static HRESULT STDMETHODCALLTYPE h_Wait(ID3D12CommandQueue* q, ID3D12Fence* fence, UINT64 v)
{
    int i = QueueIndex(q);
    if (i >= 0)
    {
        InterlockedIncrement(&g_queues[i].waits);
        FenceOwner* f = FenceSlot(fence, false);
        LONG from = f ? f->queue : -1;
        InterlockedIncrement(&g_queues[i].waitOn[from >= 0 && from < MAX_QUEUES ? from : MAX_QUEUES]);
    }
    return o_Wait(q, fence, v);
}

static const char* QueueType(int t)
{
    switch (t)
    {
    case D3D12_COMMAND_LIST_TYPE_DIRECT:  return "DIRECT";
    case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "COMPUTE";
    case D3D12_COMMAND_LIST_TYPE_COPY:    return "COPY";
    default:                              return "OTHER";
    }
}

static void HookQueueMethods(void* queue)
{
    if (InterlockedExchange(&g_queueHooks, 1)) return;
    void** vt = *(void***)queue;
    struct { int idx; void* det; void** orig; const char* name; } m[] = {
        { VT_Q_ExecuteCommandLists, (void*)h_ExecuteCommandLists, (void**)&o_ExecuteCommandLists, "ExecuteCommandLists" },
        { VT_Q_Signal,              (void*)h_Signal,              (void**)&o_Signal,              "Signal" },
        { VT_Q_Wait,                (void*)h_Wait,                (void**)&o_Wait,                "Wait" },
    };
    char ok[160] = {};
    HookLock lock;
    for (auto& x : m)
    {
        MH_STATUS s = MH_CreateHook(vt[x.idx], x.det, x.orig);
        if (s == MH_OK) s = MH_EnableHook(vt[x.idx]);
        strcat_s(ok, sizeof(ok), ok[0] ? ", " : "");
        strcat_s(ok, sizeof(ok), x.name);
        if (s != MH_OK) { strcat_s(ok, sizeof(ok), " ("); strcat_s(ok, sizeof(ok), MH_StatusToString(s)); strcat_s(ok, sizeof(ok), ")"); }
    }
    Log("QUEUE: hooked %s on the queues' code", ok);
}

static void NoteQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, void* q)
{
    if (!q || !d) return;
    // the pools follow the game's queues (SubWatchQueue); the mod's probe isn't one
    ID3D12CommandQueue* queue = NULL;
    if (!t_probeQueue && SUCCEEDED(((IUnknown*)q)->QueryInterface(IID_PPV_ARGS(&queue))))
    {
        SubWatchQueue(dev, queue);
        queue->Release();
    }
    LONG i = InterlockedIncrement(&g_nQueues) - 1;
    if (i >= MAX_QUEUES) { Log("QUEUE: more than %d queues; the rest are not counted", MAX_QUEUES); return; }
    g_queues[i].type = d->Type; g_queues[i].prio = d->Priority;
    g_queues[i].q = q;
    Log("QUEUE %ld: %s, priority %d, flags 0x%X, node mask 0x%X", i, QueueType(d->Type), d->Priority,
        (unsigned)d->Flags, d->NodeMask);
    HookQueueMethods(q);
}

// [Advanced] RaiseDirectQueue / [Fix] RaiseCopyQueue = 1 create the game's DIRECT
// (graphics) / COPY queues at HIGH priority (experiments; priority is fixed
// when a queue is created). The QUEUES lines at the lift (10/19): at the
// boundary the copy queue goes from 0 to 60-160 submissions a second and the
// graphics queue's GPU-side waits rise by about one per upload, so a faster
// copy queue may mean less waiting for the frame.
static const D3D12_COMMAND_QUEUE_DESC* QueueDesc(const D3D12_COMMAND_QUEUE_DESC* d, D3D12_COMMAND_QUEUE_DESC& copy)
{
    if (!d || d->Priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) return d;
    bool raise = (d->Type == D3D12_COMMAND_LIST_TYPE_DIRECT && g_cfg.raiseDirectQueue) ||
                 (d->Type == D3D12_COMMAND_LIST_TYPE_COPY && g_cfg.raiseCopyQueue);
    if (!raise) return d;
    copy = *d;
    copy.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    return &copy;
}

static HRESULT STDMETHODCALLTYPE h_CreateCommandQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, REFIID riid, void** pp)
{
    D3D12_COMMAND_QUEUE_DESC copy;
    d = QueueDesc(d, copy);
    HRESULT hr = o_CreateCommandQueue(dev, d, riid, pp);
    if (SUCCEEDED(hr) && pp) NoteQueue(dev, d, *pp);
    return hr;
}

static HRESULT STDMETHODCALLTYPE h_CreateCommandQueue1(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* d, REFIID creator, REFIID riid, void** pp)
{
    D3D12_COMMAND_QUEUE_DESC copy;
    d = QueueDesc(d, copy);
    HRESULT hr = o_CreateCommandQueue1(dev, d, creator, riid, pp);
    if (SUCCEEDED(hr) && pp) NoteQueue(dev, d, *pp);
    return hr;
}

// Two lines a second: each active queue's submissions, command lists, signals
// and GPU-side waits (and whose fence they waited for).
static DWORD WINAPI QueueStatsThread(LPVOID)
{
    LONG seenPresents = 0, seenSubmits = 0;
    int quiet = 0;          // half-seconds with work submitted but no Present through the hooks
    bool warned = false;
    for (;;)
    {
        Sleep(500);
        {   // the Present watchdog: the game keeps submitting work but no frame reaches the hooks
            LONG pc = g_presentCalls, sc = g_submitsAll;
            if (pc != seenPresents)
            {
                if (warned)
                    Log("FRAMES: Present is reaching the mod again (after %.0f s without) - frame lines resume", quiet / 2.0);
                warned = false; quiet = 0;
            }
            else if (pc > 0 && sc != seenSubmits && ++quiet == 20 && !warned)   // armed by the first frame: startup work comes before it
            {
                char mod[MAX_PATH] = "none"; UINT_PTR base = 0;
                void* last = g_lastPresentCaller;
                if (last) ModuleOf(last, mod, sizeof(mod), &base);
                const char* m = strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod;
                Log("FRAMES: no Present through the mod's hooks for 10 s while the game keeps submitting work (%ld Presents "
                    "seen in all) - no frame lines from here; the last Present came from %s+0x%llX", pc, m,
                    (unsigned long long)(last ? (UINT_PTR)last - base : 0));
                warned = true;
            }
            seenPresents = pc; seenSubmits = sc;
        }
        LONG n = g_nQueues; if (n > MAX_QUEUES) n = MAX_QUEUES;
        if (!n || g_cfg.logging < 2) continue;
        char line[1024]; int p = 0; line[0] = 0;
        for (int i = 0; i < n; ++i)
        {
            QueueInfo& q = g_queues[i];
            LONG s = InterlockedExchange(&q.submits, 0), l = InterlockedExchange(&q.lists, 0);
            LONG sg = InterlockedExchange(&q.signals, 0), w = InterlockedExchange(&q.waits, 0);
            char on[160]; int op = 0; on[0] = 0;
            for (int k = 0; k <= MAX_QUEUES; ++k)
            {
                LONG c = InterlockedExchange(&q.waitOn[k], 0);
                if (!c) continue;
                if (k < MAX_QUEUES) op += _snprintf_s(on + op, sizeof(on) - op, _TRUNCATE, "%s%ld on Q%d", op ? " " : "", c, k);
                else op += _snprintf_s(on + op, sizeof(on) - op, _TRUNCATE, "%s%ld on a fence no queue signalled", op ? " " : "", c);
            }
            if (!s && !sg && !w) continue;
            p += _snprintf_s(line + p, sizeof(line) - p, _TRUNCATE, "%sQ%d %.1s %ld/%ld s%ld w%ld%s%s%s",
                             p ? " | " : "", i, QueueType(q.type), s, l, sg, w, on[0] ? " (" : "", on, on[0] ? ")" : "");
        }
        if (p) Log2("QUEUES at %.0f s (submits/lists, signals, waits): %s", Ms(Now() - g_qpc0) / 1000.0, line);
    }
}

// ----------------------------------------------------------------------------
// The test mode: ishimurapatch_test.txt in the game folder lists runs, one
// per launch, so a tester's whole test is that file and the released mod:
//   [Test]  Next = 1, Seconds = 300 (a launch without a crash ends then),
//           optional Folder (where results go; the desktop otherwise), and any
//           settings for every run
//   [Run1]  Name = what it tries, then its settings: any ini key (Suballocate,
//           RaiseCopyQueue, CrashInfo, DebugLayer, ...), Class.Field = value
//           lines (replacing the ini's), Engine = 0 (no [Engine] lines and no
//           texture pool cap), and the pools' insides: PoolGpu, PoolCpu,
//           PoolKinds, PoolNoUav, PoolHeapOnly, SkipResidency, ZeroedHeaps,
//           NoPrewarm, NoGrower (TestRun); Seconds (this launch's length);
//           AfterMark: end this many seconds after the mark key instead (a
//           later press restarts it; Seconds is the limit until a first press);
//           SqueezeMB + SqueezeAt: take that much graphics memory that many
//           seconds in, as another program (OBS, a browser) would - the game's
//           budget falls by it (the texture pool test)
// Settings go [Test] then [RunN] over the player's ini, which isn't changed.
// A GPU crash, or Seconds without one, ends a launch with a box saying what
// to do next, and the result, the log and any crash report go to "Ishimura
// Patch test" on the desktop. A launch that ends without a result (the game
// closed early) runs again, once. After the last run Next is 0, the folder is
// zipped and the mod runs as the ini says. A run with DebugLayer = 1 is
// skipped where Windows' Graphics Tools aren't installed.
// ----------------------------------------------------------------------------
static void PtCopy(const char* from, const char* name)
{
    char to[MAX_PATH];
    _snprintf_s(to, sizeof(to), _TRUNCATE, "%s%s", g_pt.out, name);
    FILE* in = _fsopen(from, "rb", _SH_DENYNO);   // the log is open for writing
    FILE* out = NULL;
    if (in && fopen_s(&out, to, "wb") == 0 && out)
    {
        char buf[65536];
        size_t got;
        while ((got = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, got, out);
    }
    if (out) fclose(out);
    if (in) fclose(in);
}

// A run's name and its keys that aren't ini settings, from the file.
static TestRun PtRunName(int n)
{
    TestRun r;
    char sec[16];
    _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", n);
    GetPrivateProfileStringA(sec, "Name", sec, r.name, sizeof(r.name), g_pt.state);
    auto key = [&](const char* k, int def) {
        return GetPrivateProfileIntA(sec, k, GetPrivateProfileIntA("Test", k, def, g_pt.state), g_pt.state);
    };
    r.def = key("PoolGpu", 1) != 0;
    r.host = key("PoolCpu", 1) != 0;
    r.kinds = key("PoolKinds", 3) & 3;
    r.noUav = key("PoolNoUav", 0) != 0;
    r.heapOnly = key("PoolHeapOnly", 0);
    r.skipResidency = key("SkipResidency", 0) != 0;
    r.zeroed = key("ZeroedHeaps", 0) != 0;
    r.noPrewarm = key("NoPrewarm", 0) != 0;
    r.noGrower = key("NoGrower", 0) != 0;
    r.seconds = GetPrivateProfileIntA(sec, "Seconds", 0, g_pt.state);
    r.afterMark = key("AfterMark", 0);
    r.squeezeMB = key("SqueezeMB", 0);
    r.squeezeAt = key("SqueezeAt", 120);
    return r;
}

// One test's result: a line in results.txt and the state file, the files copied, and on to the next test.
static void PtRecord(int n, const char* result, const char* crashPath, bool copyLog = true)
{
    char line[1200], key[8], name[64];
    _snprintf_s(line, sizeof(line), _TRUNCATE, "Test %d of %d (%s): %s", n, g_pt.count, PtRunName(n).name, result);
    char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%sresults.txt", g_pt.out);
    FILE* f = _fsopen(path, "a", _SH_DENYNO);
    if (f) { fprintf(f, "%s\n", line); fclose(f); }
    _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", n);
    WritePrivateProfileStringA("Results", key, result, g_pt.state);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "test %d log.txt", n);
    if (copyLog) PtCopy(g_files.logPath, name);
    if (crashPath)
    {
        _snprintf_s(name, sizeof(name), _TRUNCATE, "test %d crash report.txt", n);
        PtCopy(crashPath, name);
    }
    _snprintf_s(key, sizeof(key), _TRUNCATE, "%d", n < g_pt.count ? n + 1 : 0);
    WritePrivateProfileStringA("Test", "Next", key, g_pt.state);
    WritePrivateProfileStringA("Test", "Running", "0", g_pt.state);
    WritePrivateProfileStringA("Test", "Tries", "0", g_pt.state);
    Log("POOL TEST: %s", line);
}

static void PtBox(const char* text)
{
    MessageBoxA(NULL, text, "Ishimura Patch test", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
}
// After the last test: the folder zipped beside itself with Windows' own tar
// (in Windows 10 1803 and later), so the tester sends one file. False: no zip.
static bool PtZip(char* zip, size_t size)
{
    char parent[MAX_PATH];
    strcpy_s(parent, sizeof(parent), g_pt.out);
    size_t n = strlen(parent);
    if (n && parent[n - 1] == '\\') parent[n - 1] = 0;
    char* name = strrchr(parent, '\\');
    if (!name) return false;
    *name++ = 0;   // parent: the desktop; name: the folder's
    _snprintf_s(zip, size, _TRUNCATE, "%s\\%s.zip", parent, name);
    DeleteFileA(zip);
    char sys[MAX_PATH], cmd[4 * MAX_PATH];
    if (!GetSystemDirectoryA(sys, MAX_PATH)) return false;
    _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "\"%s\\tar.exe\" -a -c -f \"%s\" -C \"%s\" \"%s\"", sys, zip, parent, name);
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return false;
    DWORD waited = WaitForSingleObject(pi.hProcess, 30000), code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    bool ok = waited == WAIT_OBJECT_0 && code == 0 && GetFileAttributesA(zip) != INVALID_FILE_ATTRIBUTES;
    Log("POOL TEST: results %s", ok ? "zipped" : "NOT zipped (the folder is still there)");
    return ok;
}

// The last box's text, once the results are zipped (or not).
static void PtDoneText(char* text, size_t size)
{
    char zip[MAX_PATH];
    bool zipped = PtZip(zip, sizeof(zip));
    _snprintf_s(text, size, _TRUNCATE, "That was the last test - thank you!\n\n%s\n\nThe mod is back to your normal settings now.",
        zipped ? "Everything is in \"Ishimura Patch test.zip\" on your desktop. Please send that file."
               : "Everything is in the \"Ishimura Patch test\" folder on your desktop. Please send that folder "
                 "(right-click it > Send to > Compressed (zipped) folder, and send the zip).");
}
static DWORD WINAPI PtDoneBox(LPVOID)
{
    char text[768];
    PtDoneText(text, sizeof(text));
    PtBox(text);
    return 0;
}

// The debug-layer test: D3D12's validation, switched on before the game makes
// its device. Its errors and warnings go to the log every 100 ms and before a
// crash report, each kind of message 5 times at most (one bad call a frame
// would bury the rest). results.txt gets the first error about heaps or placed
// resources - the pools' side - and the first error of any kind.
struct PtDebug
{
    SRWLOCK          lock = SRWLOCK_INIT;
    ID3D12InfoQueue* q = NULL;
    bool             on = false;
    volatile LONG    errors = 0, warnings = 0;
    char             first[200] = "", firstPool[200] = "";   // for results.txt
    struct { D3D12_MESSAGE_ID id; int n; } seen[256] = {};    // lines logged per kind of message
};
static PtDebug g_ptd;

static bool PtGraphicsTools()
{
    char path[MAX_PATH];
    UINT n = GetSystemDirectoryA(path, MAX_PATH);
    if (!n || n >= MAX_PATH - 24) return false;
    strcat_s(path, sizeof(path), "\\d3d12SDKLayers.dll");
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static void PtEnableDebugLayer()
{
    typedef HRESULT (WINAPI* PFN_DEBUG)(REFIID, void**);
    PFN_DEBUG getDebug = (PFN_DEBUG)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12GetDebugInterface");
    ID3D12Debug* d = NULL;
    if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(&d))) && d)
    {
        d->EnableDebugLayer();
        d->Release();
        g_ptd.on = true;
        Log("POOL TEST: D3D12 debug layer on");
    }
    else Log("POOL TEST: the D3D12 debug layer could not be switched on");
}

static void PtDrain()
{
    AcquireSRWLockExclusive(&g_ptd.lock);
    if (ID3D12InfoQueue* q = g_ptd.q)
    {
        UINT64 n = q->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i)
        {
            SIZE_T len = 0;
            if (FAILED(q->GetMessage(i, NULL, &len)) || !len) continue;
            D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
            if (m && SUCCEEDED(q->GetMessage(i, m, &len)))
            {
                bool err = m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR, warn = m->Severity == D3D12_MESSAGE_SEVERITY_WARNING;
                if (err) InterlockedIncrement(&g_ptd.errors); else if (warn) InterlockedIncrement(&g_ptd.warnings);
                if (err && !g_ptd.first[0]) strncpy_s(g_ptd.first, sizeof(g_ptd.first), m->pDescription, _TRUNCATE);
                if (err && !g_ptd.firstPool[0] && (strstr(m->pDescription, "Heap") || strstr(m->pDescription, "Placed") ||
                                                   strstr(m->pDescription, "Ishimura")))
                    strncpy_s(g_ptd.firstPool, sizeof(g_ptd.firstPool), m->pDescription, _TRUNCATE);
                int k = 0;
                while (k < 256 && g_ptd.seen[k].n && g_ptd.seen[k].id != m->ID) ++k;
                bool show = k == 256 || g_ptd.seen[k].n < 5;
                if (k < 256) { g_ptd.seen[k].id = m->ID; ++g_ptd.seen[k].n; }
                if ((err || warn) && show)
                    Log("DEBUG LAYER %s (id %d): %s", m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : err ? "ERROR" : "warning",
                        (int)m->ID, m->pDescription);
            }
            free(m);
        }
        q->ClearStoredMessages();
    }
    ReleaseSRWLockExclusive(&g_ptd.lock);
}
static DWORD WINAPI PtDebugThread(LPVOID)
{
    for (;;) { PtDrain(); Sleep(100); }
}

// The box after a test: what happened and what's next. OK closes the game
// (at the menu, or already crashed: nothing to lose), so the tester only
// relaunches. Everything is on disk by now; the log is flushed per line.
static void PtNextBox(const char* what)
{
    char text[768];
    if (g_pt.n == g_pt.count)
    {
        PtDoneText(text, sizeof(text) - 40);
        strcat_s(text, sizeof(text), "\n\nPress OK to close the game.");
    }
    else
        _snprintf_s(text, sizeof(text), _TRUNCATE, "Test %d of %d is done%s.\n\nPress OK to close the game, then launch it again for test %d.",
            g_pt.n, g_pt.count, what, g_pt.n + 1);
    PtBox(text);
    Log("POOL TEST: closing the game (the tester pressed OK)");
    TerminateProcess(GetCurrentProcess(), 0);
}

// At launch (LoadConfig, before the ini is read): is a test on, and which run?
static void PoolTestStart(const char* gameDir)
{
    _snprintf_s(g_pt.state, sizeof(g_pt.state), _TRUNCATE, "%sishimurapatch_test.txt", gameDir);
    int next = GetPrivateProfileIntA("Test", "Next", 0, g_pt.state);
    if (next < 1) return;
    char sec[16], probe[8];
    for (g_pt.count = 0;; ++g_pt.count)   // the runs: [Run1], [Run2], ... while they have keys
    {
        _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", g_pt.count + 1);
        if (!GetPrivateProfileSectionA(sec, probe, sizeof(probe), g_pt.state)) break;
    }
    if (next > g_pt.count) return;
    g_pt.seconds = GetPrivateProfileIntA("Test", "Seconds", 300, g_pt.state);
    if (g_pt.seconds < 10) g_pt.seconds = 10;
    char desk[MAX_PATH];   // where the folder goes: the desktop, or [Test] Folder (for trying the test out)
    GetPrivateProfileStringA("Test", "Folder", "", desk, sizeof(desk), g_pt.state);
    if (!desk[0] && FAILED(SHGetFolderPathA(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desk))) strcpy_s(desk, sizeof(desk), gameDir);
    _snprintf_s(g_pt.out, sizeof(g_pt.out), _TRUNCATE, "%s\\Ishimura Patch test\\", desk);
    SHCreateDirectoryExA(NULL, g_pt.out, NULL);
    int running = GetPrivateProfileIntA("Test", "Running", 0, g_pt.state);
    int tries = running == next ? GetPrivateProfileIntA("Test", "Tries", 0, g_pt.state) : 0;
    bool tools = PtGraphicsTools();
    for (;;)   // past a run that ended twice without a result, or one this PC can't run
    {
        _snprintf_s(sec, sizeof(sec), _TRUNCATE, "Run%d", next);
        bool debug = GetPrivateProfileIntA(sec, "DebugLayer", GetPrivateProfileIntA("Test", "DebugLayer", 0, g_pt.state), g_pt.state) != 0;
        if (tries >= 2)
            PtRecord(next, "no result, twice (the game closed before the test ended: closed early, or a crash the mod didn't catch)", NULL);
        else if (debug && !tools)
            PtRecord(next, "skipped (Windows' Graphics Tools aren't installed)", NULL, false);
        else break;
        tries = 0;
        if (++next > g_pt.count)
        {
            HANDLE t = CreateThread(NULL, 0, PtDoneBox, NULL, 0, NULL);
            if (t) CloseHandle(t);
            return;
        }
    }
    char v[8];
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", next);
    WritePrivateProfileStringA("Test", "Running", v, g_pt.state);
    _snprintf_s(v, sizeof(v), _TRUNCATE, "%d", tries + 1);
    WritePrivateProfileStringA("Test", "Tries", v, g_pt.state);
    g_pt.n = next;
    g_pt.tries = tries + 1;
    g_pt.run = PtRunName(next);
    g_pt.v = &g_pt.run;
}

// The end of this launch's test: a GPU crash (crashName set), or the timer.
static void PoolTestEnd(const char* crashName, HRESULT reason, const char* crashPath)
{
    if (!g_pt.v || InterlockedCompareExchange(&g_pt.ended, 1, 0) != 0) return;
    char result[1024];
    double upS = Ms(Now() - g_qpc0) / 1000.0;
    if (crashName)
        _snprintf_s(result, sizeof(result), _TRUNCATE, "CRASHED %.0f s in (%s 0x%08lX)", upS, crashName, (unsigned long)reason);
    else
        _snprintf_s(result, sizeof(result), _TRUNCATE, "no crash in %.0f s", upS);
    _snprintf_s(result + strlen(result), sizeof(result) - strlen(result), _TRUNCATE,
        " | %ld resources pooled, %ld fell back | %ld priority calls on pooled resources, %ld MakeResident/Evict | texture pool cap %ld, remembered low %d MB",
        g_sub.made, g_sub.fellBack, g_sub.priorityMoved, g_pt.residencyPooled, g_autoPool, g_pm.lowMB);
    if (g_ptd.on)
    {
        PtDrain();
        _snprintf_s(result + strlen(result), sizeof(result) - strlen(result), _TRUNCATE,
            " | debug layer: %ld errors, %ld warnings%s%s%s%s", g_ptd.errors, g_ptd.warnings,
            g_ptd.firstPool[0] ? "; first about heaps: " : "", g_ptd.firstPool, g_ptd.first[0] ? "; first: " : "", g_ptd.first);
    }
    PtRecord(g_pt.n, result, crashPath);
    // a crash: the game waits for the OK, so it can't quit under the box
    PtNextBox(crashName ? " (the game crashed)" : " (no crash)");
}

// The game couldn't make its device with the debug layer on (it can't be
// switched off again): this test can't run here.
static void PoolTestDebugFailed(HRESULT hr)
{
    if (!g_pt.v || InterlockedCompareExchange(&g_pt.ended, 1, 0) != 0) return;
    char result[128];
    _snprintf_s(result, sizeof(result), _TRUNCATE, "couldn't run: the game's device failed with the debug layer on (0x%08lX)", (unsigned long)hr);
    PtRecord(g_pt.n, result, NULL);
    PtNextBox(" (it couldn't run on this PC - that's fine)");
}

// SqueezeMB: graphics memory taken mid-session, as another program would. The
// heaps are the game's own, so like FakeVramMB's filler they come off the
// budget the mod reads (g_fakeFill); kept until the game closes.
static void PtSqueeze(ID3D12Device* dev, int mb)
{
    UINT64 step = 256ull << 20;
    int want = (mb + 255) / 256, made = 0;
    ID3D12Pageable** heaps = new ID3D12Pageable*[want];
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = step;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    for (; made < want; ++made)
    {
        ID3D12Heap* h = NULL;
        if (FAILED(o_CH ? o_CH(dev, &hd, IID_PPV_ARGS(&h)) : dev->CreateHeap(&hd, IID_PPV_ARGS(&h))) || !h) break;
        h->SetName(L"Ishimura Patch test squeeze");
        heaps[made] = h;
    }
    ID3D12Device1* d1 = NULL;
    if (made && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
    {
        D3D12_RESIDENCY_PRIORITY* pr = new D3D12_RESIDENCY_PRIORITY[made];
        for (int i = 0; i < made; ++i) pr[i] = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
        d1->SetResidencyPriority(made, heaps, pr);
        delete[] pr;
        d1->Release();
    }
    delete[] heaps;
    g_fakeFill += (UINT64)made * step;
    char vram[160];
    VramText(vram, sizeof(vram));
    Log("POOL TEST: took %d MB of graphics memory (SqueezeMB), as another program would - the budget the mod reads falls by it | %s",
        made * 256, vram);
}

// No crash in Seconds since the device was set up: this test passes.
static DWORD WINAPI PoolTestTimer(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    int total = g_pt.run.seconds > 0 ? g_pt.run.seconds : g_pt.seconds, waited = 0;
    if (g_pt.run.squeezeMB > 0 && g_pt.run.squeezeAt < total)
    {
        Sleep(g_pt.run.squeezeAt * 1000);
        waited = g_pt.run.squeezeAt;
        PtSqueeze(dev, g_pt.run.squeezeMB);
    }
    dev->Release();
    if (g_pt.run.afterMark > 0)
    {
        LONGLONG t0 = Now();
        for (;;)
        {
            Sleep(250);
            LONGLONG mark = g_pt.lastMark, now = Now();
            if (mark ? now - mark >= g_pt.run.afterMark * g_qpcFreq : now - t0 >= (total - waited) * g_qpcFreq) break;
        }
    }
    else Sleep((total - waited) * 1000);
    PoolTestEnd(NULL, S_OK, NULL);
    return 0;
}

// ----------------------------------------------------------------------------
// Crash info ([Advanced] CrashInfo). Windows' DRED is switched on just before
// the game makes its device (CrashInfo 2: for a bad memory access, the address
// and what was allocated there; 3: also the GPU work in flight). At 1 there is
// no DRED and no GPU cost: the report has the reason, the mod's side and the frames. If the device is
// removed (a GPU hang or fault: the game's "DirectX error" box), all of it
// goes to ishimurapatch_crash_<date>_<time>.log, which a relaunch doesn't
// overwrite, with the mod's own state. The pools' heaps carry names
// ("Ishimura Patch DEFAULT block 3"), so a fault in one of them says so.
// ----------------------------------------------------------------------------
struct CrashState
{
    bool          dredOn = false;
    ID3D12Device* dev = NULL;            // a reference, held for the watcher
    volatile LONG written = 0;
    // the last frames, for the report: when each ended (QPC) and how long it took
    static const int RECENT = 8192;
    LONGLONG      at[RECENT];
    float         ms[RECENT];
    volatile LONG n = 0;
};
static CrashState g_crash;

static void EnableDred()
{
    static bool tried = false;
    if (tried || !g_cfg.crashInfo) return;
    tried = true;
    if (g_cfg.crashInfo < 2)
    {
        Log("CRASH INFO: on (a GPU crash is saved to ishimurapatch_crash_<date>_<time>.log; CrashInfo 2 adds Windows' DRED)");
        return;
    }
    typedef HRESULT (WINAPI* PFN_DEBUG)(REFIID, void**);
    PFN_DEBUG getDebug = (PFN_DEBUG)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12GetDebugInterface");
    ID3D12DeviceRemovedExtendedDataSettings* s = NULL;
    if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(&s))) && s)
    {
        // breadcrumbs mark every GPU command (about 2% of GPU time at the lift, uncapped): CrashInfo 3 only
        s->SetAutoBreadcrumbsEnablement(g_cfg.crashInfo >= 3 ? D3D12_DRED_ENABLEMENT_FORCED_ON : D3D12_DRED_ENABLEMENT_FORCED_OFF);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->Release();
        g_crash.dredOn = true;
        Log("CRASH INFO: on (DRED page faults%s; a GPU crash is saved to ishimurapatch_crash_<date>_<time>.log)",
            g_cfg.crashInfo >= 3 ? " and breadcrumbs" : "");
    }
    else Log("CRASH INFO: DRED not available on this system - a GPU crash still gets a crash file, without the GPU's side");
}

static void NoteFrame(LONGLONG end, double ms)
{
    LONG i = g_crash.n % CrashState::RECENT;
    g_crash.at[i] = end; g_crash.ms[i] = (float)ms;
    InterlockedIncrement(&g_crash.n);
}

static const char* RemovedReason(HRESULT r, const char** meaning)
{
    switch ((unsigned long)r)
    {
    case 0x887A0006: *meaning = "the GPU took too long on its work and Windows reset it (a hang / TDR)"; return "DXGI_ERROR_DEVICE_HUNG";
    case 0x887A0005: *meaning = "the driver removed the device (a driver crash or the GPU dropping out)"; return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887A0007: *meaning = "the GPU was given an invalid command and had to be reset"; return "DXGI_ERROR_DEVICE_RESET";
    case 0x887A0020: *meaning = "the driver hit an internal error"; return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case 0x887A0001: *meaning = "an invalid call"; return "DXGI_ERROR_INVALID_CALL";
    default:         *meaning = "see the code"; return "other";
    }
}
static const char* BreadcrumbOp(int op)
{
    static const char* names[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
        "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView",
        "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
        "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64",
        "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2",
        "ProcessFrames1", "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
        "CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
        "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh",
        "EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier", "BeginCommandList", "DispatchGraph", "SetProgram" };
    return op >= 0 && op < (int)(sizeof(names) / sizeof(names[0])) ? names[op] : "?";
}
static const char* AllocType(int t)
{
    switch (t)
    {
    case 19: return "command queue"; case 20: return "command allocator"; case 21: return "pipeline state"; case 22: return "command list";
    case 23: return "fence"; case 24: return "descriptor heap"; case 25: return "heap"; case 27: return "query heap";
    case 28: return "command signature"; case 29: return "pipeline library"; case 34: return "resource"; case 42: return "state object";
    default: return "other";
    }
}
static void Wide(char* out, size_t n, const char* a, const wchar_t* w)
{
    if (a && *a) { strncpy_s(out, n, a, _TRUNCATE); return; }
    if (w && *w) { _snprintf_s(out, n, _TRUNCATE, "%ls", w); return; }
    strncpy_s(out, n, "(no name)", _TRUNCATE);
}

// The reports are named by date and time, so name order is age order: delete
// all but the newest `keep`.
static void CrashKeepNewest(const char* newest, int keep)
{
    char dir[MAX_PATH], pat[MAX_PATH];
    strncpy_s(dir, sizeof(dir), newest, _TRUNCATE);
    char* slash = strrchr(dir, '\\');
    if (!slash) return;
    slash[1] = 0;
    _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%sishimurapatch_crash_*.log", dir);
    char names[64][64]; int n = 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { if (n < 64) strncpy_s(names[n++], sizeof(names[0]), fd.cFileName, _TRUNCATE); } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, n, sizeof(names[0]), [](const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); });
    for (int i = 0; i < n - keep; ++i)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s%s", dir, names[i]);
        DeleteFileA(old);
    }
}

static void WriteCrashFile(HRESULT reason, const char* seenBy)
{
    if (InterlockedCompareExchange(&g_crash.written, 1, 0) != 0) return;
    if (g_ptd.on) PtDrain();   // the debug layer's last words into the log, for the report's end of the log
    SYSTEMTIME st; GetLocalTime(&st);
    char path[MAX_PATH];
    strncpy_s(path, sizeof(path), g_files.logPath, _TRUNCATE);
    char* dot = strrchr(path, '.');
    if (!dot) return;
    _snprintf_s(dot, path + sizeof(path) - dot, _TRUNCATE, "_crash_%04d%02d%02d_%02d%02d%02d.log",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    FILE* f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) { Log("CRASH: the GPU device was removed, but %s could not be written", path); return; }
    setvbuf(f, NULL, _IONBF, 0);   // straight to disk: if the game quits mid-report, what was written stays, most important first
    double upS = Ms(Now() - g_qpc0) / 1000.0;
    const char* meaning;
    const char* name = RemovedReason(reason, &meaning);
    fprintf(f, "Ishimura Patch v%s%s (build %s) - crash report\n", MOD_VERSION, BUILD_KIND, BUILD_STAMP);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d, %.0f s after the game started (seen by %s)\n\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, upS, seenBy);
    fprintf(f, "WHAT HAPPENED\nThe game's graphics device was removed: %s (0x%08lX): %s.\n\n", name, (unsigned long)reason, meaning);

    // the mod's side
    char sum[256] = "", vram[160] = "";
    if (g_sub.tierOk) SubSummary(sum, sizeof(sum));
    VramText(vram, sizeof(vram));
    PoolCrashed();
    fprintf(f, "THE MOD\nMemory fix (Suballocate): %s | %s\n%ld live, %ld made, %ld fell back, %ld block failures, growth held at the budget %ld times, %ld empty blocks given back, %ld residency priorities moved to blocks\n%s\n",
            g_sub.on ? "on" : "off", sum[0] ? sum : "no pools", g_sub.live, g_sub.made, g_sub.fellBack, g_sub.heapFails,
            g_sub.budgetHeld, g_sub.givenBack, g_sub.priorityMoved, vram);
    fprintf(f, "Logging %d | RaiseCopyQueue %d | Reflex %d | MaxFps %d | engine settings %d | CrashInfo %d (DRED %s)\n\n",
            g_cfg.logging, g_cfg.raiseCopyQueue, g_cfg.reflex, g_cfg.maxFps, g_cfg.nEngine, g_cfg.crashInfo, g_crash.dredOn ? "on" : "off");

    // DRED: the bad memory access, if that's what it was, and the GPU work in flight
    ID3D12DeviceRemovedExtendedData1* dred = NULL;
    if (g_crash.dev && g_crash.dredOn && SUCCEEDED(g_crash.dev->QueryInterface(IID_PPV_ARGS(&dred))) && dred)
    {
        D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pf)) && pf.PageFaultVA)
        {
            bool ours = false;
            fprintf(f, "BAD MEMORY ACCESS (page fault) at GPU address 0x%016llX\n", (unsigned long long)pf.PageFaultVA);
            for (int pass = 0; pass < 2; ++pass)
            {
                const D3D12_DRED_ALLOCATION_NODE1* node = pass ? pf.pHeadRecentFreedAllocationNode : pf.pHeadExistingAllocationNode;
                fprintf(f, "  %s there:%s\n", pass ? "Recently freed" : "Allocated", node ? "" : " none");
                for (int k = 0; node && k < 40; node = node->pNext, ++k)
                {
                    char nm[160]; Wide(nm, sizeof(nm), node->ObjectNameA, node->ObjectNameW);
                    if (strncmp(nm, "Ishimura Patch", 14) == 0) ours = true;
                    fprintf(f, "    %s: %s\n", AllocType(node->AllocationType), nm);
                }
            }
            fprintf(f, "  => %s\n\n", ours ? "the address is IN ONE OF THE MOD'S MEMORY BLOCKS"
                                          : "no memory block of the mod's is listed at the address");
        }
        else fprintf(f, "BAD MEMORY ACCESS: none recorded (not a page fault)\n\n");

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc = {};
        if (g_cfg.crashInfo < 3) fprintf(f, "GPU WORK IN FLIGHT: not recorded (CrashInfo = 3 records it)\n\n");
        else if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&bc)))
        {
            int lists = 0, shown = 0;
            for (const D3D12_AUTO_BREADCRUMB_NODE1* n = bc.pHeadAutoBreadcrumbNode; n; n = n->pNext) ++lists;
            fprintf(f, "GPU WORK IN FLIGHT (DRED breadcrumbs, %d command lists recorded; unfinished ones below)\n", lists);
            for (const D3D12_AUTO_BREADCRUMB_NODE1* n = bc.pHeadAutoBreadcrumbNode; n && shown < 12; n = n->pNext)
            {
                UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                if (done >= n->BreadcrumbCount) continue;
                ++shown;
                char q[96], l[96]; Wide(q, sizeof(q), n->pCommandQueueDebugNameA, n->pCommandQueueDebugNameW);
                Wide(l, sizeof(l), n->pCommandListDebugNameA, n->pCommandListDebugNameW);
                fprintf(f, "  queue %s, list %s: %u of %u operations done\n", q, l, done, n->BreadcrumbCount);
                UINT from = done > 4 ? done - 4 : 0, to = done + 6 < n->BreadcrumbCount ? done + 6 : n->BreadcrumbCount;
                for (UINT i = from; i < to; ++i)
                    fprintf(f, "    %s %u %s\n", i < done ? "done" : i == done ? ">>>>" : "    ", i, BreadcrumbOp(n->pCommandHistory[i]));
            }
            if (!shown) fprintf(f, "  none unfinished\n");
            fputc('\n', f);
        }
        dred->Release();
    }
    else if (g_cfg.crashInfo < 2) fprintf(f, "GPU SIDE: not recorded (CrashInfo = 2 adds what was at a bad memory access, 3 also the GPU's work)\n\n");
    else fprintf(f, "GPU SIDE: DRED %s, so there is no record of the GPU's work.\n\n", g_crash.dredOn ? "data unavailable" : "was off");

    // the last 30 seconds of frames
    LONG n = g_crash.n, have = n < CrashState::RECENT ? n : CrashState::RECENT;
    LONGLONG endAt = n ? g_crash.at[(n - 1) % CrashState::RECENT] : 0;
    int frames = 0, slow = 0; double sum2 = 0, worst = 0;
    for (LONG k = 0; k < have; ++k)
    {
        LONG i = (n - 1 - k) % CrashState::RECENT;
        if (Ms(endAt - g_crash.at[i]) > 30000.0) break;
        ++frames; sum2 += g_crash.ms[i]; if (g_crash.ms[i] > worst) worst = g_crash.ms[i];
        if (g_crash.ms[i] >= g_cfg.hitchMs) ++slow;
    }
    fprintf(f, "THE LAST 30 SECONDS OF FRAMES\n%d frames, avg %.2f ms, worst %.1f ms, %d at %d ms or more; the last frame ended %.1f s before this report\n",
            frames, frames ? sum2 / frames : 0.0, worst, slow, g_cfg.hitchMs, n ? Ms(Now() - endAt) / 1000.0 : 0.0);
    for (LONG k = have - 1, listed = 0; k >= 0; --k)
    {
        LONG i = (n - 1 - k) % CrashState::RECENT;
        if (Ms(endAt - g_crash.at[i]) > 30000.0 || g_crash.ms[i] < g_cfg.hitchMs) continue;
        if (++listed > 60) break;
        fprintf(f, "  %.1f ms, %.1f s before the last frame\n", g_crash.ms[i], Ms(endAt - g_crash.at[i]) / 1000.0);
    }
    fputc('\n', f);

    // the end of the log
    FILE* in = _fsopen(g_files.logPath, "rb", _SH_DENYNO);
    if (in)
    {
        fseek(in, 0, SEEK_END);
        long len = ftell(in), take = len < 48 * 1024 ? len : 48 * 1024;
        fseek(in, len - take, SEEK_SET);
        char* buf = (char*)malloc((size_t)take + 1);
        size_t got = buf ? fread(buf, 1, (size_t)take, in) : 0;
        fclose(in);
        if (buf)
        {
            buf[got] = 0;
            char* start = take < len ? strchr(buf, '\n') : NULL;
            fprintf(f, "THE END OF ishimurapatch.log\n%s", start ? start + 1 : buf);
            free(buf);
        }
    }
    fclose(f);
    Log("CRASH: the GPU device was removed (%s, 0x%08lX) - details saved to %s", name, (unsigned long)reason, path);
    CrashKeepNewest(path, 10);
    PoolTestEnd(name, reason, path);
}

// Polls the device every 50 ms (one cheap call), for a removal the game reports
// with its own error box, or by quitting, without presenting another frame.
// The game asking why its device failed (Dead Space's "DirectX error" box comes
// from this call): the report is written before the answer goes back, so before
// the game can show its box or quit.
typedef HRESULT (STDMETHODCALLTYPE* PFN_GDRR)(ID3D12Device*);
static PFN_GDRR o_GetDeviceRemovedReason;
static HRESULT DeviceReason() { return o_GetDeviceRemovedReason ? o_GetDeviceRemovedReason(g_crash.dev) : g_crash.dev->GetDeviceRemovedReason(); }
static HRESULT STDMETHODCALLTYPE h_GetDeviceRemovedReason(ID3D12Device* d)
{
    HRESULT r = o_GetDeviceRemovedReason(d);
    if (r != S_OK && g_cfg.crashInfo && g_crash.dev && !g_crash.written) WriteCrashFile(r, "the game asking why its device failed");
    return r;
}

// A failed Present: write the report right here, before the game can exit on it.
static void CrashSeen(HRESULT presentHr)
{
    if (!g_cfg.crashInfo || !g_crash.dev || g_crash.written) return;
    HRESULT r = DeviceReason();
    WriteCrashFile(r != S_OK ? r : presentHr, "a failed Present");
}

static DWORD WINAPI CrashWatchThread(LPVOID)
{
    while (!g_crash.written)
    {
        Sleep(50);
        HRESULT r = DeviceReason();
        if (r != S_OK) { WriteCrashFile(r, "the crash watcher"); break; }
    }
    return 0;
}

#ifdef CRASH_TEST
// Test builds only (cl /DCRASH_TEST=n): crash the GPU 12 s in, to check the crash file.
//   1 = remove the device (ID3D12Device5::RemoveDevice)
//   2 = a bad memory access: WriteBufferImmediate to an address nothing owns
//   3 = evict the pools' DEFAULT blocks while a buffer in one of them is copied from
//   4 = the same under memory pressure: 32 GB of other heaps first, so the evicted blocks really leave the card
static DWORD WINAPI CrashTestThread(LPVOID param)
{
    ID3D12Device* dev = (ID3D12Device*)param;
    Sleep(12000);
    Log("CRASH TEST %d: starting", CRASH_TEST);
#if CRASH_TEST == 6
    // residency priority on pooled resources: the block follows its residents, up and back down, with no invalid call
    {
        D3D12_HEAP_PROPERTIES hp6 = {}; hp6.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd6 = {}; rd6.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd6.Width = 65536; rd6.Height = 1; rd6.DepthOrArraySize = 1;
        rd6.MipLevels = 1; rd6.SampleDesc.Count = 1; rd6.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r1 = NULL; ID3D12Resource* r2 = NULL;
        dev->CreateCommittedResource(&hp6, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd6, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r1));
        dev->CreateCommittedResource(&hp6, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd6, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r2));
        auto blockOf = [](ID3D12Resource* r) -> SubBlock* {
            IUnknown* u = NULL; UINT sz = sizeof(u);
            if (!r || FAILED(r->GetPrivateData(SUB_TRACKER_GUID, &sz, &u)) || !u) return NULL;
            SubBlock* b = static_cast<SubTracker*>(u)->slot.block; u->Release(); return b; };
        SubBlock* b1 = blockOf(r1); SubBlock* b2 = blockOf(r2);
        Log("CRASH TEST 6: two pooled buffers, %s block", b1 && b1 == b2 ? "same" : "NOT the same");
        ID3D12Device1* d1 = NULL;
        if (b1 && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))))
        {
            ID3D12Pageable* one[] = { r1 }; ID3D12Pageable* two[] = { r2 };
            D3D12_RESIDENCY_PRIORITY hi = D3D12_RESIDENCY_PRIORITY_HIGH, lo = D3D12_RESIDENCY_PRIORITY_LOW;
            HRESULT h1 = d1->SetResidencyPriority(1, one, &hi);
            Log("CRASH TEST 6: r1 HIGH -> 0x%08lX, block 0x%08X (want HIGH 0x%08X)", (unsigned long)h1, b1->applied, (unsigned)hi);
            HRESULT h2 = d1->SetResidencyPriority(1, two, &lo);
            Log("CRASH TEST 6: r2 LOW -> 0x%08lX, block 0x%08X (still HIGH: r1 is high)", (unsigned long)h2, b1->applied);
            r1->Release(); r1 = NULL;
            Sleep(1500);   // the grower thread brings the block down
            Log("CRASH TEST 6: r1 freed, block 0x%08X (want the rest's highest: NORMAL 0x%08X, other residents unset)", b1->applied, (unsigned)D3D12_RESIDENCY_PRIORITY_NORMAL);
            d1->Release();
        }
        Log("CRASH TEST 6: device reason 0x%08lX (0 = no removal)", (unsigned long)dev->GetDeviceRemovedReason());
        if (r2) r2->Release();
    }
#elif CRASH_TEST == 5
    // the game's residency calls on a resource the memory fix placed in a block: legal or a device removal?
    {
        D3D12_HEAP_PROPERTIES hp5 = {}; hp5.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd5 = {}; rd5.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd5.Width = 65536; rd5.Height = 1; rd5.DepthOrArraySize = 1;
        rd5.MipLevels = 1; rd5.SampleDesc.Count = 1; rd5.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = NULL;
        dev->CreateCommittedResource(&hp5, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd5, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&r));
        Log("CRASH TEST 5: pooled buffer %s (%ld pooled)", r ? "made" : "FAILED", g_sub.made);
        ID3D12Pageable* pg[] = { r };
        HRESULT e1 = dev->Evict(1, pg);
        Log("CRASH TEST 5: Evict on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)e1, (unsigned long)dev->GetDeviceRemovedReason());
        HRESULT m1 = dev->MakeResident(1, pg);
        Log("CRASH TEST 5: MakeResident on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)m1, (unsigned long)dev->GetDeviceRemovedReason());
        ID3D12Device3* d3 = NULL; ID3D12Fence* f5 = NULL;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d3))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f5))))
        {
            HRESULT q1 = d3->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_NONE, 1, pg, f5, 1);
            Sleep(500);
            Log("CRASH TEST 5: EnqueueMakeResident on it -> 0x%08lX, device reason 0x%08lX", (unsigned long)q1, (unsigned long)dev->GetDeviceRemovedReason());
        }
    }
#elif CRASH_TEST == 1
    ID3D12Device5* d5 = NULL;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d5)))) { d5->RemoveDevice(); d5->Release(); }
#else
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList2* cl = NULL; ID3D12Fence* fe = NULL;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, IID_PPV_ARGS(&cl));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe));
    q->SetName(L"crash test queue"); cl->SetName(L"crash test list");
#if CRASH_TEST == 2
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp = { 0x7FFF00000000ull, 0xDEADBEEF };
    cl->WriteBufferImmediate(1, &wp, NULL);
#else
    // a small buffer made the game's way, so the memory fix places it in a DEFAULT block
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 65536; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* src = NULL; ID3D12Resource* dst = NULL;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&src));
    Log("CRASH TEST 3: source buffer %s (%ld pooled so far)", src ? "made" : "FAILED", g_sub.made);
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&dst));
    ID3D12Pageable* heaps[SUB_MAX_BLOCKS]; UINT nh = 0;
    AcquireSRWLockShared(&g_sub.lock);
    SubPool& p = g_sub.pools[POOL_DEFAULT];
    for (LONG i = 0; i < p.count; ++i) if (p.blocks[i] && p.blocks[i]->heap) heaps[nh++] = p.blocks[i]->heap;
    ReleaseSRWLockShared(&g_sub.lock);
    HRESULT he = dev->Evict(nh, heaps);
    Log("CRASH TEST 3: evicted %u DEFAULT blocks (0x%08lX); copying from a buffer in one", nh, (unsigned long)he);
#if CRASH_TEST == 4
    // memory pressure: fill the card past its budget, so Windows has to page the evicted blocks out
    {
        D3D12_HEAP_DESC fill = {}; fill.SizeInBytes = 512ull << 20; fill.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        int made = 0;
        for (int i = 0; i < 64; ++i)
        {
            ID3D12Heap* h = NULL;
            if (FAILED(dev->CreateHeap(&fill, IID_PPV_ARGS(&h))) || !h) break;
            ++made;   // kept on purpose: the test ends in a crash or the app's exit
        }
        char vram[160]; VramText(vram, sizeof(vram));
        Log("CRASH TEST 4: added %d x 512 MB of other heaps | %s", made, vram);
        Sleep(2000);
    }
#endif
    if (src && dst) cl->CopyBufferRegion(dst, 0, src, 0, 65536);
#endif
    cl->Close();
    ID3D12CommandList* lists[] = { cl };
    q->ExecuteCommandLists(1, lists);
    q->Signal(fe, 1);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    fe->SetEventOnCompletion(1, ev);
    DWORD w = WaitForSingleObject(ev, 10000);
    Log("CRASH TEST %d: GPU work %s; device reason now 0x%08lX", CRASH_TEST, w == WAIT_OBJECT_0 ? "finished" : "timed out",
        (unsigned long)dev->GetDeviceRemovedReason());
#endif
    return 0;
}
#endif

static void PatchDevice(ID3D12Device* dev, const char* how)
{
    if (InterlockedCompareExchange(&g_devicePatched, 1, 0) != 0) return;
    void** vt = *(void***)dev;
    int level = 0;
    {
        IUnknown* u = NULL;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device3), (void**)&u))) { level = 3; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device4), (void**)&u))) { level = 4; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device8), (void**)&u))) { level = 8; u->Release(); }
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12Device10), (void**)&u))) { level = 10; u->Release(); }
    }
    char mod[MAX_PATH], ver[64]; UINT_PTR base;
    ModuleOf(vt, mod, sizeof(mod), &base);
    FileVersion(mod, ver, sizeof(ver));
    Log("setup: device found via %s | vtable %s+0x%llX (version %s) | interfaces up to ID3D12Device%d",
        how, mod, (unsigned long long)((UINT_PTR)vt - base), ver, level ? level : 1);
    g_adapterLuid = dev->GetAdapterLuid();
    InterlockedExchange(&g_adapterKnown, 1);
    if (g_cfg.crashInfo)
    {
        if (g_cfg.crashInfo >= 2 && !g_crash.dredOn) Log("CRASH INFO: the device was made before DRED could be switched on - a crash file has no GPU side");
        dev->AddRef();
        g_crash.dev = dev;
        HANDLE ct = CreateThread(NULL, 0, CrashWatchThread, NULL, 0, NULL);
        if (ct) CloseHandle(ct);
    }
    if (g_ptd.on)
    {
        ID3D12InfoQueue* q = NULL;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q)
        {
            AcquireSRWLockExclusive(&g_ptd.lock);
            g_ptd.q = q;   // kept: the device lives as long as the game
            ReleaseSRWLockExclusive(&g_ptd.lock);
            HANDLE dt = CreateThread(NULL, 0, PtDebugThread, NULL, 0, NULL);
            if (dt) CloseHandle(dt);
        }
        else Log("POOL TEST: the debug layer's message queue isn't there - no messages this session");
    }
#ifdef CRASH_TEST
    dev->AddRef();
    { HANDLE tt = CreateThread(NULL, 0, CrashTestThread, dev, 0, NULL); if (tt) CloseHandle(tt); }
#endif

    struct { int idx; void* det; void** orig; int need; const char* name; } slots[] = {
        { VT_CreateCommandQueue,       (void*)h_CreateCommandQueue,  (void**)&o_CreateCommandQueue,  0, "CreateCommandQueue" },
        { VT_CreateCommandQueue1,      (void*)h_CreateCommandQueue1, (void**)&o_CreateCommandQueue1, 9, "CreateCommandQueue1" },
        { VT_CreateCommittedResource,  (void*)h_CCR,  (void**)&o_CCR,  0,  "CreateCommittedResource" },
        { VT_CreateHeap,               (void*)h_CH,   (void**)&o_CH,   0,  "CreateHeap" },
        { VT_CreatePlacedResource,     (void*)h_CPR,  (void**)&o_CPR,  0,  "CreatePlacedResource" },
        { VT_CreateReservedResource,   (void*)h_CRR,  (void**)&o_CRR,  0,  "CreateReservedResource" },
        { VT_MakeResident,             (void*)h_MakeResident, (void**)&o_MakeResident, 0, "MakeResident" },
        { VT_Evict,                    (void*)h_Evict, (void**)&o_Evict, 0, "Evict" },
        { VT_GetDeviceRemovedReason,   (void*)h_GetDeviceRemovedReason, (void**)&o_GetDeviceRemovedReason, 0, "GetDeviceRemovedReason" },
        { VT_EnqueueMakeResident,      (void*)h_Enqueue, (void**)&o_Enqueue, 3, "EnqueueMakeResident" },
        { VT_SetResidencyPriority,     (void*)h_SetResidencyPriority, (void**)&o_SetResidencyPriority, 1, "SetResidencyPriority" },
        { VT_CreateCommittedResource1, (void*)h_CCR1, (void**)&o_CCR1, 4,  "CreateCommittedResource1" },
        { VT_CreateHeap1,              (void*)h_CH1,  (void**)&o_CH1,  4,  "CreateHeap1" },
        { VT_CreateReservedResource1,  (void*)h_CRR1, (void**)&o_CRR1, 4,  "CreateReservedResource1" },
        { VT_CreateCommittedResource2, (void*)h_CCR2, (void**)&o_CCR2, 8,  "CreateCommittedResource2" },
        { VT_CreatePlacedResource1,    (void*)h_CPR1, (void**)&o_CPR1, 8,  "CreatePlacedResource1" },
        { VT_CreateCommittedResource3, (void*)h_CCR3, (void**)&o_CCR3, 10, "CreateCommittedResource3" },
        { VT_CreatePlacedResource2,    (void*)h_CPR2, (void**)&o_CPR2, 10, "CreatePlacedResource2" },
        { VT_CreateReservedResource2,  (void*)h_CRR2, (void**)&o_CRR2, 10, "CreateReservedResource2" },
        { VT_CreateGraphicsPipelineState, (void*)h_CGPS, (void**)&o_CGPS, 0, "CreateGraphicsPipelineState" },
        { VT_CreateComputePipelineState,  (void*)h_CCPS, (void**)&o_CCPS, 0, "CreateComputePipelineState" },
        { VT_CreatePipelineLibrary,    (void*)h_CPL,  (void**)&o_CPL,  3,  "CreatePipelineLibrary" },
        { VT_CreatePipelineState,      (void*)h_CPS,  (void**)&o_CPS,  3,  "CreatePipelineState" },
        { VT_CreateCommandAllocator,   (void*)h_CCA,  (void**)&o_CCA,  0,  "CreateCommandAllocator" },
    };
    char okList[1024] = {}, skipList[512] = {};
    for (auto& s : slots)
    {
        bool have = s.need == 0 || level >= s.need;
        char* list = have ? okList : skipList;
        size_t size = have ? sizeof(okList) : sizeof(skipList);
        bool ok = have && PatchSlot(vt, s.idx, s.det, s.orig);
        if (have && !ok) list = skipList, size = sizeof(skipList);
        strcat_s(list, size, list[0] ? ", " : "");
        strcat_s(list, size, s.name);
        if (have && !ok) strcat_s(list, size, " (patch FAILED)");
    }
    Log("setup: hooked %s", okList);
    if (skipList[0]) Log("setup: not hooked (interface not offered) %s", skipList);

    dev->AddRef();
    HANDLE t = CreateThread(NULL, 0, PresentHookThread, dev, 0, NULL);
    if (t) CloseHandle(t); else dev->Release();
}

static HRESULT CreateDeviceBody(PFN_D3D12CreateDevice orig, const char* how, IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    if (!g_devicePatched)
    {
        EnableDred();   // before the device: DRED settings apply to devices made after them
        if (g_cfg.debugLayer && !g_ptd.on) PtEnableDebugLayer();
    }
    HRESULT hr = orig(adapter, fl, riid, pp);
    if (FAILED(hr) && pp && g_ptd.on && !g_devicePatched) PoolTestDebugFailed(hr);
    if (SUCCEEDED(hr) && pp && *pp && !g_devicePatched)
    {
        ID3D12Device* dev = NULL;
        if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&dev))))
        {
            PatchDevice(dev, how);
            dev->Release();
        }
    }
    return hr;
}

static HRESULT WINAPI h_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    if (o_D3D12CreateDeviceSys) InterlockedIncrement(&g_foreignCalls);
    return CreateDeviceBody(o_D3D12CreateDevice, "the game's D3D12CreateDevice", adapter, fl, riid, pp);
}

// With a replacement d3d12.dll in the game's folder (SCSKiller's, I16): the game's call can reach Windows' own
// without passing through the replacement - sl.interposer.dll looks in the system folder itself (INFERENCE from its
// strings; the log says which it was). Hooked as well, so the device is caught either way, on time.
static HRESULT WINAPI h_D3D12CreateDeviceSys(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** pp)
{
    return CreateDeviceBody(o_D3D12CreateDeviceSys,
                            g_foreignCalls ? "Windows' D3D12CreateDevice, through the replacement d3d12.dll"
                                           : "Windows' D3D12CreateDevice, the replacement d3d12.dll saw no call",
                            adapter, fl, riid, pp);
}

// If the game made its device before the hook went in, take the same
// device ourselves after a grace period (D3D12 hands back the existing one).
static DWORD WINAPI FallbackThread(LPVOID)
{
    for (int i = 0; i < 600 && !g_devicePatched; ++i) Sleep(100);
    if (g_devicePatched || !o_D3D12CreateDevice || !GetModuleHandleA("D3D12Core.dll")) return 0;
    ID3D12Device* dev = NULL;
    if (SUCCEEDED((o_D3D12CreateDeviceSys ? o_D3D12CreateDeviceSys : o_D3D12CreateDevice)(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) && dev)
    {
        PatchDevice(dev, "fallback (the game's device existed before the hook)");
        dev->Release();
    }
    else Log("setup: fallback device NOT FOUND - no D3D12 timing this session");
    return 0;
}

// ----------------------------------------------------------------------------
// The writer (Logging 3): drains the ring into the log every 100 ms
// ----------------------------------------------------------------------------
static const char* HeapTypeName(unsigned t)
{
    switch (t)
    {
    case D3D12_HEAP_TYPE_DEFAULT:  return "DEFAULT";
    case D3D12_HEAP_TYPE_UPLOAD:   return "UPLOAD";
    case D3D12_HEAP_TYPE_READBACK: return "READBACK";
    case D3D12_HEAP_TYPE_CUSTOM:   return "CUSTOM";
    case 5:                        return "GPU_UPLOAD";
    default:                       return "-";
    }
}
static const char* DimName(unsigned d)
{
    switch (d)
    {
    case D3D12_RESOURCE_DIMENSION_BUFFER:    return "buf";
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return "tex1d";
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return "tex2d";
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return "tex3d";
    default:                                 return "-";
    }
}

static void WriteEvent(const Event& e)
{
    const char* who = (e.slot >= 0 && e.slot < MAX_SLOTS) ? g_slots[e.slot].name : "?";
    char fail[32] = "";
    if (FAILED(e.hr)) _snprintf_s(fail, sizeof(fail), _TRUNCATE, " FAILED 0x%08lX", (unsigned long)e.hr);
    switch (CatOf((Kind)e.kind))
    {
    case C_COMMITTED:
    case C_SUB:
    case C_PLACED:
    case C_RESERVED:
        LogAt(e.qpc, "CR %-10s %-26s %-8s hf=0x%03X | %-5s %llux%ux%u mips %u fmt %u rf=0x%02X | %9.1f KB | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, HeapTypeName(e.heapType), e.heapFlags, DimName(e.dim),
              (unsigned long long)e.width, e.height, e.depth, e.mips, e.format, e.resFlags,
              e.bytes / 1024.0, Ms(e.dur), Ms(e.wait), fail);
        return;
    case C_HEAP:
        LogAt(e.qpc, "HP %-10s %-26s %-8s hf=0x%03X | %9.1f KB | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, HeapTypeName(e.heapType), e.heapFlags, e.bytes / 1024.0,
              Ms(e.dur), Ms(e.wait), fail);
        return;
    default: break;
    }
    if (e.kind == K_FRAME)
        LogAt(e.qpc, "FRAME %.2f ms | creates %u %.1f MB | thread-ms in creates %.2f (wait %.2f) | other KMT waits %.2f",
              Ms(e.dur), e.count, e.bytes / 1048576.0, Ms((LONGLONG)e.width), Ms(e.wait), Ms(e.extra));
    else
        LogAt(e.qpc, "RS %-19s %-26s n=%u | %.3f ms (wait %.3f)%s",
              KIND_NAME[e.kind], who, e.count, Ms(e.dur), Ms(e.wait), fail);
}

static DWORD WINAPI WriterThread(LPVOID)
{
    LONG64 cursor = 0, dropped = 0;
    for (;;)
    {
        Sleep(100);
        LONG64 head = g_ringHead;
        if (head - cursor > RING_SIZE) { dropped += head - RING_SIZE - cursor; cursor = head - RING_SIZE; }
        while (cursor < head)
        {
            Event* slot = &g_ring[cursor & (RING_SIZE - 1)];
            LONG64 s = slot->seq;
            if (s != cursor + 1)
            {
                if (s > cursor + 1 || s == 0 && g_ringHead - cursor > RING_SIZE) { ++dropped; ++cursor; continue; }
                break;   // claimed, not yet published: next pass
            }
            Event copy = *slot;
            if (slot->seq != cursor + 1) { ++dropped; ++cursor; continue; }   // lapped while copying
            WriteEvent(copy);
            ++cursor;
        }
        if (dropped) { Log("ring: %lld events dropped (the writer fell behind)", dropped); dropped = 0; }
    }
}

// ----------------------------------------------------------------------------
// The capture key (Logging 3): the Mouse Fix capture, by ms stamps
// ----------------------------------------------------------------------------
static const double CAPTURE_WINDOW_MS = 60000.0;
static volatile LONG g_captureBusy = 0;

static WORD KeyVk(const char* k)
{
    if (!k || !k[0]) return 0;
    if ((k[0] == 'F' || k[0] == 'f') && k[1] >= '1' && k[1] <= '9')
    {
        int n = atoi(k + 1);
        if (n >= 1 && n <= 12) return (WORD)(VK_F1 + n - 1);
    }
    if (!k[1] && ((k[0] >= 'A' && k[0] <= 'Z') || (k[0] >= '0' && k[0] <= '9'))) return (WORD)k[0];
    if (!k[1] && k[0] >= 'a' && k[0] <= 'z') return (WORD)(k[0] - 32);
    // the mouse's side buttons: Mouse4 = back (XBUTTON1), Mouse5 = forward (XBUTTON2)
    if (_stricmp(k, "Mouse4") == 0) return VK_XBUTTON1;
    if (_stricmp(k, "Mouse5") == 0) return VK_XBUTTON2;
    return 0;
}
static bool GameHasFocus()
{
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// A line's stamp ("%10.3f| " at Logging 3), or -1 for an unstamped line.
static double StampOf(const char* line)
{
    for (int i = 0; i < 16 && line[i] && line[i] != '\n'; ++i)
        if (line[i] == '|') return atof(line);
    return -1.0;
}

// Copies the lines of text that belong in a capture: the session's start
// (while *header, up to "init done"), setup lines, and every line stamped
// from `from` on.
static void CaptureCopy(FILE* out, char* text, double from, bool* header, bool* said)
{
    for (char* line = text; *line; )
    {
        char* end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        // The searches stop at this line's end: unbounded, each one ran to
        // the end of the whole log, and a capture of an 8 MB log never
        // finished (0.1.1 in-game, 10/18).
        if (end) *end = 0;
        // a stamped line reads "%10.3f| "; setup lines are kept whatever their stamp
        char* bar = (char*)memchr(line, '|', n < 16 ? n : 16);
        double stamp = bar ? atof(line) : -1.0;
        bool setup = strstr(line, "| setup:") != NULL;
        bool done = *header && strstr(line, "--- ishimurapatch init done ---") != NULL;
        if (end) *end = '\n';
        bool inWindow = stamp >= from;
        if (!*header && inWindow && !*said) { fputs("... (the log up to the last minute left out, setup lines kept)\r\n", out); *said = true; }
        if (*header || inWindow || setup) fwrite(line, 1, n, out);
        if (done) *header = false;
        line += n;
    }
}

static DWORD WINAPI CaptureLog(LPVOID param)
{
    double stampNow = *(double*)&param;
    FILE* in = _fsopen(g_files.logPath, "rb", _SH_DENYNO);
    if (!in) { InterlockedExchange(&g_captureBusy, 0); return 0; }
    fseek(in, 0, SEEK_END);
    long len = ftell(in);
    fseek(in, 0, SEEK_SET);
    char* buf = (len > 0) ? (char*)malloc((size_t)len + 1) : NULL;
    size_t got = buf ? fread(buf, 1, (size_t)len, in) : 0;
    fclose(in);
    if (!buf) { InterlockedExchange(&g_captureBusy, 0); return 0; }
    buf[got] = 0;
    SYSTEMTIME st; GetLocalTime(&st);
    char path[MAX_PATH];
    strncpy_s(path, sizeof(path), g_files.logPath, _TRUNCATE);
    char* dot = strrchr(path, '.');
    if (!dot) { free(buf); InterlockedExchange(&g_captureBusy, 0); return 0; }
    _snprintf_s(dot, path + sizeof(path) - dot, _TRUNCATE, "_capture_%04d%02d%02d_%02d%02d%02d.log",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    FILE* out = NULL;
    if (fopen_s(&out, path, "wb") != 0 || !out) { free(buf); Log("CAPTURE: could not write %s", path); InterlockedExchange(&g_captureBusy, 0); return 0; }
    double from = stampNow - CAPTURE_WINDOW_MS;
    bool header = true, said = false;
    // After a roll the log opens with the session's start and the roll mark:
    // copy that, then the window's part from the previous segment if the
    // window reaches back past the roll, then the rest.
    char* body = buf;
    char* mark = strstr(buf, LOG_ROLL_MARK);
    if (mark)
    {
        char* eol = strchr(mark, '\n');
        body = eol ? eol + 1 : mark + strlen(mark);
        char keep = *body;
        *body = 0;
        CaptureCopy(out, buf, from, &header, &said);
        *body = keep;
        header = false;
        char* first = body;   // the first stamped line after the roll
        while (*first && StampOf(first) < 0) { char* e = strchr(first, '\n'); first = e ? e + 1 : first + strlen(first); }
        if (!*first || StampOf(first) > from)
        {
            char prev[MAX_PATH];
            PreviousLogPath(prev, sizeof(prev));
            FILE* p = _fsopen(prev, "rb", _SH_DENYNO);
            char* line = p ? (char*)malloc(65536) : NULL;
            bool started = false;   // its start and setup lines are in the copy above
            while (line && fgets(line, 65536, p))
            {
                if (!started) { started = strstr(line, "--- ishimurapatch init done ---") != NULL; continue; }
                double stamp = StampOf(line);
                if (stamp < 0 || stamp < from || strstr(line, "| setup:")) continue;
                if (!said) { fputs("... (the log up to the last minute left out, setup lines kept)\r\n", out); said = true; }
                fputs(line, out);
            }
            free(line);
            if (p) fclose(p);
        }
    }
    CaptureCopy(out, body, from, &header, &said);
    fclose(out);
    free(buf);
    Log("CAPTURE: saved to %s", path);
    InterlockedExchange(&g_captureBusy, 0);
    return 0;
}

// Rewrites one "Key = value" line in a section of the ini, keeping the rest
// of the file (comments, spacing) as it is. False if the line isn't there.
static bool IniSetValue(const char* section, const char* key, const char* value)
{
    FILE* f = NULL;
    if (fopen_s(&f, g_files.iniPath, "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (1 << 20)) { fclose(f); return false; }
    char* text = (char*)malloc(size + 1);
    if (!text) { fclose(f); return false; }
    size = (long)fread(text, 1, size, f);
    text[size] = 0;
    fclose(f);

    size_t keyLen = strlen(key), secLen = strlen(section);
    bool inSection = false;
    char* hit = NULL;
    for (char* line = text; *line; )
    {
        char* end = strchr(line, '\n');
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '[')
            inSection = _strnicmp(p + 1, section, secLen) == 0 && p[1 + secLen] == ']';
        else if (inSection && _strnicmp(p, key, keyLen) == 0 && (p[keyLen] == ' ' || p[keyLen] == '\t' || p[keyLen] == '='))
        { hit = p; break; }
        if (!end) break;
        line = end + 1;
    }
    bool ok = false;
    if (hit)
    {
        // keep everything up to and including "= " and the line's ending
        char* eq = strchr(hit, '=');
        char* eol = hit + strcspn(hit, "\r\n");
        if (eq && eq < eol)
        {
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') ++v;
            if (fopen_s(&f, g_files.iniPath, "wb") == 0 && f)
            {
                fwrite(text, 1, v - text, f);
                fputs(value, f);
                fputs(eol, f);
                fclose(f);
                ok = true;
            }
        }
    }
    free(text);
    return ok;
}

// Soft rising (on) or falling (off) chime: two short sine notes, made once as
// a small WAV in memory and played through the normal Windows audio path, so
// it comes out of the game's sound device at its volume. (Beep() can go to
// another device, follow a muted "System sounds", or be off altogether when
// a tune-up tool has disabled the beep driver.)
struct ChimeNote { double hz; int ms; };

static BYTE* MakeChime(const ChimeNote* notes, int count)
{
    const int RATE = 44100, FADE = RATE * 8 / 1000;   // 8 ms fades: no clicks
    const double LOUDNESS = 0.22;                      // of full scale: soft
    int samples = 0;
    for (int n = 0; n < count; ++n) samples += RATE * notes[n].ms / 1000;
    DWORD dataBytes = (DWORD)samples * 2, totalBytes = 44 + dataBytes;
    BYTE* wav = (BYTE*)malloc(totalBytes);
    if (!wav) return NULL;
    // RIFF header: 16-bit mono PCM
    DWORD header[11] = { 'FFIR', totalBytes - 8, 'EVAW', ' tmf', 16, 0x00010001, (DWORD)RATE, (DWORD)RATE * 2,
                         0x00100002, 'atad', dataBytes };
    memcpy(wav, header, 44);
    short* pcm = (short*)(wav + 44);
    for (int n = 0, i = 0; n < count; ++n)
    {
        int length = RATE * notes[n].ms / 1000;
        for (int k = 0; k < length; ++k, ++i)
        {
            double envelope = min(1.0, min((double)k / FADE, (double)(length - k) / FADE));
            pcm[i] = (short)(sin(6.283185307179586 * notes[n].hz * k / RATE) * envelope * LOUDNESS * 32767);
        }
    }
    return wav;
}

// Called from the key thread only; plays without waiting. The mark key has its
// own sound, FrameScope's mark tick: one short note, so it can't be taken for
// on or off.
enum Chime { CHIME_ON, CHIME_OFF, CHIME_MARK };
static void PlayChime(Chime which)
{
    static const ChimeNote RISING[] = { { 392, 110 }, { 587, 160 } };
    static const ChimeNote FALLING[] = { { 587, 110 }, { 392, 160 } };
    static const ChimeNote MARK[] = { { 587, 90 } };
    static const struct { const ChimeNote* notes; int count; } SOUNDS[] = { { RISING, 2 }, { FALLING, 2 }, { MARK, 1 } };
    static BYTE* wavs[3] = {};
    BYTE*& wav = wavs[which];
    if (!wav) wav = MakeChime(SOUNDS[which].notes, SOUNDS[which].count);
    if (wav) PlaySoundA((LPCSTR)wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

// One line per mark in ishimurapatch_marks.txt, for the player to write what
// happened after it. Unlike the log it is added to, never replaced, so a
// relaunch can't lose the marks; each launch with a mark gets its own header.
static void WriteMark(int n, const SYSTEMTIME& st)
{
    static bool headed = false;
    bool fresh = GetFileAttributesA(g_files.marksPath) == INVALID_FILE_ATTRIBUTES;
    FILE* f = _fsopen(g_files.marksPath, "a", _SH_DENYWR);
    if (!f) return;
    if (fresh)
        fprintf(f, "Ishimura Patch marks: one line for each press of the mark key (F8 by default).\n"
                   "Write what happened and where after each one, then send this file with your\n"
                   "ishimurapatch.log. For example:\n"
                   "  mark 1 - 14:02:11 - enemy in the floor at Medical entrance\n");
    if (!headed)
    {
        const SYSTEMTIME& s = g_files.started;
        fprintf(f, "\n=== game started %04d-%02d-%02d %02d:%02d (Ishimura Patch v%s) ===\n",
            s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, MOD_VERSION);
        headed = true;
    }
    fprintf(f, "mark %d - %02d:%02d:%02d - \n", n, st.wHour, st.wMinute, st.wSecond);
    fclose(f);
}

// The mark key (Logging 2 and 3: a beep, the marks file and the log's MARK
// line; also a capture at Logging 3) and the fix's toggle key (any level).
// Both are looked up again each poll, so a live reload changes them.
// The frames around a mark (3 s before the press, 1 s after), written a second
// after the press: the median frame and every frame at least 1.3x it, timed
// from the press. That shows the stutter the player felt - how long, how long
// before the press, one frame or several - whatever HitchMs is, and at any
// frame rate. From the crash report's record of recent frames.
static const double MARK_BEFORE_MS = 3000.0, MARK_AFTER_MS = 1000.0;
static const int    MARK_LISTED = 60;   // slow frames listed at most

static void LogMarkFrames(int mark, LONGLONG press)
{
    static float ms[CrashState::RECENT], sorted[CrashState::RECENT];
    static double rel[CrashState::RECENT];
    LONG n = g_crash.n, have = n < CrashState::RECENT ? n : CrashState::RECENT, count = 0;
    for (LONG k = 0; k < have; ++k)
    {
        LONG i = (n - have + k) % CrashState::RECENT;
        double t = Ms(g_crash.at[i] - press);
        if (t < -MARK_BEFORE_MS || t > MARK_AFTER_MS) continue;
        ms[count] = g_crash.ms[i]; rel[count] = t; sorted[count] = g_crash.ms[i]; ++count;
    }
    if (!count) { Log2("MARK %d frames: none recorded around it (the game wasn't drawing)", mark); return; }
    std::nth_element(sorted, sorted + count / 2, sorted + count);
    double median = sorted[count / 2], cut = median * 1.3;
    char list[2048]; int p = 0, listed = 0, slow = 0; list[0] = 0;
    for (LONG k = 0; k < count; ++k)
    {
        if (ms[k] < cut) continue;
        if (++slow > MARK_LISTED) continue;
        p += _snprintf_s(list + p, sizeof(list) - p, _TRUNCATE, "%s%+.2f s %.1f ms", listed++ ? ", " : "", rel[k] / 1000.0, ms[k]);
    }
    if (slow > MARK_LISTED) _snprintf_s(list + p, sizeof(list) - p, _TRUNCATE, " (and %d more)", slow - MARK_LISTED);
    Log2("MARK %d frames | %.0f s before to %.0f s after: %ld frames, median %.1f ms | slow frames (1.3x the median or more, timed from the press): %s",
         mark, MARK_BEFORE_MS / 1000.0, MARK_AFTER_MS / 1000.0, count, median, slow ? list : "none");
}

static DWORD WINAPI KeyThread(LPVOID)
{
    bool was = false, tWas = false;
    struct Pending { int mark; LONGLONG press; } pending[16];
    int pendingCount = 0;
    for (;;)
    {
        Sleep(30);
        for (int k = 0; k < pendingCount; )
        {
            if (Ms(Now() - pending[k].press) < MARK_AFTER_MS) { ++k; continue; }
            LogMarkFrames(pending[k].mark, pending[k].press);
            pending[k] = pending[--pendingCount];
        }
        WORD vk = g_cfg.logging >= 2 ? KeyVk(g_cfg.captureKey) : 0;
        WORD tk = KeyVk(g_cfg.toggleKey);
        bool tDown = tk && (GetAsyncKeyState(tk) & 0x8000) != 0;
        if (tDown && !tWas && GameHasFocus())
        {
            if (!g_sub.tierOk) Log("FIX: suballocation can't be switched on (not available on this GPU, or the device isn't found yet)");
            else
            {
                LONG now = !g_sub.on;
                InterlockedExchange(&g_sub.on, now);
                // Saved to the ini too, so the file always says what's running
                // and the next launch starts the same way. The config is
                // updated first, so the reload this save triggers is a no-op.
                g_cfg.suballocate = now;
                bool saved = IniSetValue(INI_FIX, KEY_SUBALLOCATE, now ? "1" : "0");
                PlayChime(now ? CHIME_ON : CHIME_OFF);
                char sum[256];
                SubSummary(sum, sizeof(sum));
                char vram[160];
                VramText(vram, sizeof(vram));
                Log2("FIX: suballocation switched %s by the player%s | %s | %ld live, %ld made, %ld fell back | %s",
                    now ? "ON" : "OFF", saved ? " (saved to the ini)" : " (ini not updated: no " KEY_SUBALLOCATE " line in [" INI_FIX "])",
                    sum, g_sub.live, g_sub.made, g_sub.fellBack, vram);
                if (now && g_sub.growEvent) SetEvent(g_sub.growEvent);
            }
        }
        tWas = tDown;
        bool down = vk && (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (down && !was && GameHasFocus())
        {
            // A numbered mark with the time on the PC clock, so a tester's
            // note ("mark 3: enemy in the floor") finds its place in the log.
            static int marks = 0;
            SYSTEMTIME st;
            GetLocalTime(&st);
            LONGLONG press = Now();
            InterlockedExchange64(&g_pt.lastMark, press);
            Log2("MARK %d by the player at %02d:%02d:%02d (%.0f ms)", ++marks, st.wHour, st.wMinute, st.wSecond,
                Ms(press - g_qpc0));
            if (pendingCount < 16) pending[pendingCount++] = { marks, press };
            WriteMark(marks, st);
            PlayChime(CHIME_MARK);
            if (g_cfg.logging >= 3 && g_ring && InterlockedCompareExchange(&g_captureBusy, 1, 0) == 0)
            {
                Sleep(250);   // let the writer drain the frames up to the key press
                double stampNow = Ms(Now() - g_qpc0);
                Log("CAPTURE: marked by the player (the last %.0f s saved)", CAPTURE_WINDOW_MS / 1000.0);
                void* param = NULL;
                memcpy(&param, &stampNow, sizeof(stampNow));
                HANDLE t = CreateThread(NULL, 0, CaptureLog, param, 0, NULL);
                if (t) CloseHandle(t);
                else InterlockedExchange(&g_captureBusy, 0);
            }
        }
        was = down;
    }
}

// ----------------------------------------------------------------------------
// LIVE CONFIG RELOAD (the Mouse Fix design). Live: Suballocate, ToggleKey,
// [Engine], Logging 0-2, HitchMs, CaptureKey. Read at launch (a change is
// logged as waiting for the next launch): the pool sizes, which are made
// once the device exists, Logging 3, whose ring is allocated at init, and
// Probe, a thread started at init.
// ----------------------------------------------------------------------------
static void LoadConfigLive()
{
    Config c;
    {   // the same reader as boot; only Logging keeps its last value
        Config fb; fb.logging = g_cfg.logging;
        ReadConfig(c, fb);
    }
    if (g_wineMode)
    {
        c.suballocate = 0;
        c.toggleKey[0] = 0;
    }
    if (c.logging >= 3 && !g_ring) { if (g_cfg.logging < 3) Log("config: Logging = 3 takes effect next launch"); c.logging = g_cfg.logging; }
    if (c.logging != g_cfg.logging)
    {
        if (!c.logging) Log("config: Logging = 0 (live) - the log stops here");
        g_cfg.logging = c.logging;
        Log("config: Logging = %d (live)", g_cfg.logging);
    }
    if (c.hitchMs != g_cfg.hitchMs) { g_cfg.hitchMs = c.hitchMs; Log2("config: HitchMs = %d (live)", g_cfg.hitchMs); }
    if (c.maxFps != g_cfg.maxFps)
    {
        g_cfg.maxFps = c.maxFps;
        if (c.maxFps) Log2("config: MaxFps = %d (live)", c.maxFps);
        else Log2("config: MaxFps off (live)");
    }
    if (c.dataReadMBs != g_cfg.dataReadMBs)
    {
        g_cfg.dataReadMBs = c.dataReadMBs;
        if (c.dataReadMBs) Log2("FIX: data reads capped at %d MB/s (live)", c.dataReadMBs);
        else Log2("FIX: data read cap off (live)");
    }
    if (c.subGpuTextures != g_cfg.subGpuTextures)
    {
        g_cfg.subGpuTextures = c.subGpuTextures;
        Log2("FIX: GPU-written (UAV) textures %s (live; applies to resources made from now on)",
            c.subGpuTextures ? "suballocated too" : "left as the game makes them");
    }
    if (c.reflex != g_cfg.reflex)
        Log2("config: Reflex = %d - read at launch, so it takes effect next launch", c.reflex);
    if (strcmp(c.captureKey, g_cfg.captureKey))
    {
        strcpy_s(g_cfg.captureKey, sizeof(g_cfg.captureKey), c.captureKey);
        Log2("config: CaptureKey = %s (live)", g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)");
    }
    if (strcmp(c.toggleKey, g_cfg.toggleKey))
    {
        strcpy_s(g_cfg.toggleKey, sizeof(g_cfg.toggleKey), c.toggleKey);
        Log2("config: ToggleKey = %s (live)", g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)");
    }
    // Only a change in the file switches the fix, so an unrelated save
    // doesn't undo the toggle key.
    if (c.suballocate != g_cfg.suballocate)
    {
        g_cfg.suballocate = c.suballocate;
        if (!g_sub.tierOk) Log2("FIX: Suballocate = %d (live) - applied once the device is set up", c.suballocate);
        else
        {
            InterlockedExchange(&g_sub.on, c.suballocate);
            char sum[256];
            SubSummary(sum, sizeof(sum));
            Log2("FIX: suballocation switched %s (live) | %s | %ld live, %ld made, %ld fell back",
                c.suballocate ? "ON" : "OFF", sum, g_sub.live, g_sub.made, g_sub.fellBack);
            if (c.suballocate && g_sub.growEvent) SetEvent(g_sub.growEvent);
        }
    }
    {
        char later[160] = {};
        auto wait = [&](bool changed, const char* key)
        {
            if (!changed) return;
            if (later[0]) strcat_s(later, sizeof(later), ", ");
            strcat_s(later, sizeof(later), key);
        };
        wait(c.blockMB != g_cfg.blockMB, "BlockMB");
        wait(c.prewarmBlocks != g_cfg.prewarmBlocks, "PrewarmBlocks");
        wait(c.maxPoolMB != g_cfg.maxPoolMB, "MaxPoolMB");
        wait(c.maxResourceKB != g_cfg.maxResourceKB, "MaxResourceKB");
        wait(c.hostBlockMB != g_cfg.hostBlockMB, "HostBlockMB");
        wait(c.maxHostPoolMB != g_cfg.maxHostPoolMB, "MaxHostPoolMB");
        wait(c.probe != g_cfg.probe, "Probe");
        if (later[0]) Log2("config: %s changed - read at launch, so it takes effect next launch", later);
    }
    bool engine = c.nEngine != g_cfg.nEngine;
    for (int i = 0; i < c.nEngine && !engine; ++i)
        engine = strcmp(c.engine[i].cls, g_cfg.engine[i].cls) || strcmp(c.engine[i].fld, g_cfg.engine[i].fld) ||
                 strcmp(c.engine[i].val, g_cfg.engine[i].val);
    if (engine)
    {
        EnsureCs(g_engineCs);
        EnterCriticalSection(&g_engineCs.cs);
        memcpy(g_cfg.engine, c.engine, sizeof(g_cfg.engine));
        g_cfg.nEngine = c.nEngine;
        LeaveCriticalSection(&g_engineCs.cs);
        InterlockedExchange(&g_engineDirty, 1);
        if (g_engineWake) SetEvent(g_engineWake);
    }
    Log2("config reloaded");
}

// Watches the ini's timestamp; a save in any editor triggers a live reload
// within about a second. Debounced on a stable timestamp (truncate-then-
// write editors update it before the content lands), and a file too small
// to hold a setting is skipped, warned once per timestamp.
static DWORD WINAPI IniWatchThread(LPVOID)
{
    FILETIME last = { 0, 0 }, pend = { 0, 0 };
    int stable = 0;
    for (;;)
    {
        Sleep(500);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExA(g_files.iniPath, GetFileExInfoStandard, &fad))
            continue;
        if (!last.dwLowDateTime && !last.dwHighDateTime)
        { last = fad.ftLastWriteTime; continue; }
        if (CompareFileTime(&fad.ftLastWriteTime, &last) == 0)
        { stable = 0; continue; }
        if (CompareFileTime(&fad.ftLastWriteTime, &pend) != 0)
        { pend = fad.ftLastWriteTime; stable = 0; continue; }
        if (++stable < 2) continue;
        if (fad.nFileSizeHigh == 0 && fad.nFileSizeLow < 8)
        {
            static FILETIME lastWarn = { 0, 0 };
            if (CompareFileTime(&fad.ftLastWriteTime, &lastWarn) != 0)
            {
                Log2("ini reload skipped - file looks incomplete");
                lastWarn = fad.ftLastWriteTime;
            }
            continue;
        }
        last = fad.ftLastWriteTime;
        stable = 0;
        LoadConfigLive();
    }
}

// ----------------------------------------------------------------------------
// Init
// ----------------------------------------------------------------------------
static bool HookExport(const char* dll, const char* fn, void* detour, void** orig, const char* label)
{
    HMODULE m = LoadLibraryA(dll);
    void* target = m ? (void*)GetProcAddress(m, fn) : NULL;
    if (!target) { Log("%s NOT FOUND (%s!%s)", label, dll, fn); return false; }
    MH_STATUS s;
    {
        HookLock lock;
        s = MH_CreateHook(target, detour, orig);
        if (s == MH_OK) s = MH_EnableHook(target);
    }
    char mod[MAX_PATH]; UINT_PTR base;
    ModuleOf(target, mod, sizeof(mod), &base);
    Log("%s %s (%s+0x%llX)", label, s == MH_OK ? "hooked" : MH_StatusToString(s),
        strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)((UINT_PTR)target - base));
    return s == MH_OK;
}

// The d3d12.dll the game will load, and whether it's a replacement (SCSKiller's, a wrapper's: I16).
static bool LogD3D12File()
{
    HMODULE m = GetModuleHandleA("d3d12.dll");
    char path[MAX_PATH] = "", sys[MAX_PATH] = "", ver[48] = "no version";
    if (!m || !GetModuleFileNameA(m, path, MAX_PATH)) return false;
    DWORD h = 0, size = GetFileVersionInfoSizeA(path, &h);
    if (size)
    {
        void* buf = malloc(size);
        VS_FIXEDFILEINFO* fi = NULL; UINT len = 0;
        if (buf && GetFileVersionInfoA(path, 0, size, buf) && VerQueryValueA(buf, "\\", (void**)&fi, &len) && fi)
            _snprintf_s(ver, sizeof(ver), _TRUNCATE, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                        HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
        free(buf);
    }
    UINT n = GetSystemDirectoryA(sys, MAX_PATH);
    bool windows = n && _strnicmp(path, sys, n) == 0;
    Log("d3d12.dll: %s (%s)%s", path, ver, windows ? "" : " - NOT Windows' own, so Windows' is hooked as well (I16)");
    return n && !windows;
}

static DWORD WINAPI InitThread(LPVOID)
{
    // Created from DllMain while the loader lock is still held; under Wine/Proton
    // starting LoadLibrary immediately can overflow the loader's SEH stack (issue #2).
    Sleep(100);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpcFreq = f.QuadPart;
    g_qpc0 = Now();
    LoadConfig();
    p_GetThreadDescription = (PFN_GetThreadDescription)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");

    time_t now = time(NULL);
    char ts[64] = {0};
    ctime_s(ts, sizeof(ts), &now);
    if (ts[0]) { size_t n = strlen(ts); if (n && ts[n - 1] == '\n') ts[n - 1] = '\0'; }
    Log("--- Ishimura Patch v%s%s (build %s) --- %s", MOD_VERSION, BUILD_KIND, BUILD_STAMP, ts);
    Log(g_files.iniCreated ? "ishimurapatch.ini not found - created with defaults"
                           : "config loaded from ishimurapatch.ini");
#ifdef TEST_BUILD
    Log("config: MemoryFix = %d | StreamingFix = %d | ToggleKey = %s | CaptureKey = %s | Logging = %d (the rest: defaults)",
        g_cfg.suballocate, g_cfg.nEngine ? 1 : 0, g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)",
        g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)", g_cfg.logging);
#else
    Log("config: Logging = %d | HitchMs = %d | CaptureKey = %s", g_cfg.logging, g_cfg.hitchMs,
        g_cfg.captureKey[0] ? g_cfg.captureKey : "(off)");
    Log("config: Suballocate = %d | ToggleKey = %s | BlockMB = %d | PrewarmBlocks = %d | MaxPoolMB = %d | MaxResourceKB = %d"
        " | HostBlockMB = %d | MaxHostPoolMB = %d",
        g_cfg.suballocate, g_cfg.toggleKey[0] ? g_cfg.toggleKey : "(off)", g_cfg.blockMB, g_cfg.prewarmBlocks,
        g_cfg.maxPoolMB, g_cfg.maxResourceKB, g_cfg.hostBlockMB, g_cfg.maxHostPoolMB);
    Log("config: MaxFps = %d | Reflex = %d | DataReadMBs = %d | RaiseDirectQueue = %d", g_cfg.maxFps, g_cfg.reflex,
        g_cfg.dataReadMBs, g_cfg.raiseDirectQueue);
    Log("config: RaiseCopyQueue = %d | SuballocateGpuWrittenTextures = %d", g_cfg.raiseCopyQueue, g_cfg.subGpuTextures);
    Log("config: Probe = %d | CrashInfo = %d | [Engine] %d setting%s", g_cfg.probe, g_cfg.crashInfo, g_cfg.nEngine, g_cfg.nEngine == 1 ? "" : "s");
    if (g_cfg.fakeVramMB || g_cfg.debugLayer)
        Log("config: TESTING - FakeVramMB = %d | DebugLayer = %d", g_cfg.fakeVramMB, g_cfg.debugLayer);
    for (int i = 0; i < g_cfg.nEngine; ++i)
        Log("config:   %s.%s = %s", g_cfg.engine[i].cls, g_cfg.engine[i].fld, g_cfg.engine[i].val);
    if (g_wineMode)
        Log("wine/proton detected: Suballocate forced off, ToggleKey disabled for vkd3d-proton");
#endif
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
        unsigned long long size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        // Each store's exe has its own size; one that matches neither is a game update or a changed exe
        const char* build = size == 423070256ull ? "the Steam build"
                          : size == 399984176ull ? "the EA App build"
                          : "not a known Steam or EA App build";
        Log("game: %s (%llu bytes, %s)", exe, size, build);
    }
    {
        char cpu[96] = "CPU n/a";
        DWORD n = sizeof(cpu);
        RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, NULL, cpu, &n);
        for (char* c = cpu + strlen(cpu); c > cpu && c[-1] == ' '; ) *--c = 0;   // some CPUs pad the name
        char win[32] = "?", ver[32] = "";
        n = sizeof(win); RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild", RRF_RT_REG_SZ, NULL, win, &n);
        n = sizeof(ver); RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", RRF_RT_REG_SZ, NULL, ver, &n);
        MEMORYSTATUSEX ms = { sizeof(ms) };
        GlobalMemoryStatusEx(&ms);
        SYSTEM_INFO si = {};
        GetNativeSystemInfo(&si);
        Log("SYSTEM: %s, %lu threads | %.1f GB RAM (%.1f GB free) | Windows build %s%s%s",
            cpu, si.dwNumberOfProcessors, ms.ullTotalPhys / 1073741824.0, ms.ullAvailPhys / 1073741824.0,
            win, ver[0] ? ", " : "", ver);
    }
    {
        // The ASI loader's names this game loads at startup. The mod ships as dinput8.dll since 0.3.10
        // (winmm.dll before); an update that kept the old file leaves two loaders in the folder.
        static const char* const LOADERS[] = { "dinput8.dll", "winmm.dll", "version.dll" };
        char dir[MAX_PATH], found[96] = "";
        strncpy_s(dir, sizeof(dir), g_files.iniPath, _TRUNCATE);
        char* slash = strrchr(dir, '\\');
        int n = 0;
        if (slash)
            for (const char* name : LOADERS)
            {
                strcpy_s(slash + 1, dir + sizeof(dir) - (slash + 1), name);
                if (GetFileAttributesA(dir) != INVALID_FILE_ATTRIBUTES)
                    _snprintf_s(found + strlen(found), sizeof(found) - strlen(found), _TRUNCATE, "%s%s", n++ ? ", " : "", name);
            }
        if (n > 1)
            Log("LOADER: %s are in the game folder - more than one ASI loader? Since 0.3.10 the mod ships dinput8.dll: "
                "delete winmm.dll if it came from an older Ishimura Patch", found);
        else
            Log("loader: %s", n ? found : "none of dinput8.dll, winmm.dll, version.dll in the game folder");
    }
    if (g_pt.v)
        Log("POOL TEST: test %d of %d - %s (try %d) | results to %s", g_pt.n, g_pt.count, g_pt.v->name, g_pt.tries, g_pt.out);
    {   // OptiScaler's frame generation needs NVIDIA Reflex, which Reflex = 0 keeps out (trexy, I15; Q37)
        char opti[MAX_PATH];
        DWORD len = GetModuleFileNameA(NULL, opti, MAX_PATH);
        char* slash = len ? strrchr(opti, '\\') : NULL;
        if (slash)
        {
            strcpy_s(slash + 1, MAX_PATH - (slash + 1 - opti), "OptiScaler.ini");
            if (GetFileAttributesA(opti) != INVALID_FILE_ATTRIBUTES)
                Log(g_cfg.reflex ? "OptiScaler found (OptiScaler.ini in the game folder), Reflex = 1"
                                 : "OptiScaler found (OptiScaler.ini in the game folder) with Reflex = 0: if you use its frame "
                                   "generation, set Reflex = 1 in ishimurapatch.ini - frame gen needs it");
        }
    }
    Log("clock: QPC frequency %lld, qpc0 %lld (stamps are ms since qpc0; PresentMon's TimeInQPC is the same clock)",
        g_qpcFreq, g_qpc0);

    if (g_cfg.logging >= 3)
    {
        g_ring = (Event*)VirtualAlloc(NULL, sizeof(Event) * RING_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_ring) Log("ring: allocation FAILED - per-request lines off this session");
    }

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK) Log("MinHook init FAILED (%s) - nothing hooked", MH_StatusToString(mh));
    else
    {
        HookExport("gdi32.dll", "D3DKMTWaitForSynchronizationObjectFromCpu", (void*)h_KmtWait,
                   (void**)&o_KmtWait, "residency wait (D3DKMTWaitForSynchronizationObjectFromCpu)");
        if (GetModuleHandleA("D3D12Core.dll"))
            Log("note: D3D12Core.dll already loaded at init - the device may predate the hook (fallback armed)");
        HookExport("d3d12.dll", "D3D12CreateDevice", (void*)h_D3D12CreateDevice,
                   (void**)&o_D3D12CreateDevice, "D3D12CreateDevice");
        if (LogD3D12File())
        {
            char sys[MAX_PATH] = "";
            if (GetSystemDirectoryA(sys, MAX_PATH) && strcat_s(sys, sizeof(sys), "\\d3d12.dll") == 0)
                HookExport(sys, "D3D12CreateDevice", (void*)h_D3D12CreateDeviceSys,
                           (void**)&o_D3D12CreateDeviceSys, "D3D12CreateDevice (Windows' own)");
        }
        HookExport("ntdll.dll", "NtReadFile", (void*)h_NtReadFile, (void**)&o_NtReadFile,
                   "file reads (NtReadFile, for [Advanced] DataReadMBs)");
        if (!g_cfg.reflex)
        {
            if (GetModuleHandleA("sl.reflex.dll")) Log("REFLEX: sl.reflex.dll already loaded - too late to keep it out this session");
            HookExport("ntdll.dll", "LdrLoadDll", (void*)h_LdrLoadDll, (void**)&o_LdrLoadDll, "DLL loads (LdrLoadDll, to keep sl.reflex.dll out)");
        }
    }

    Log("--- ishimurapatch init done ---");

    HANDLE t;
    if ((g_cfg.nEngine || g_cfg.suballocate) && (t = CreateThread(NULL, 0, EarlyEngineThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, FallbackThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, QueueStatsThread, NULL, 0, NULL))) CloseHandle(t);
    if (o_NtReadFile && (t = CreateThread(NULL, 0, ThrottleThread, NULL, 0, NULL))) CloseHandle(t);
    if (g_cfg.logging >= 3 && g_ring)
        if ((t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, KeyThread, NULL, 0, NULL))) CloseHandle(t);
    if (g_cfg.probe && (t = CreateThread(NULL, 0, ProbeWatchThread, NULL, 0, NULL))) CloseHandle(t);
    g_engineWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (g_engineWake && (t = CreateThread(NULL, 0, EngineThread, NULL, 0, NULL))) CloseHandle(t);
    if ((t = CreateThread(NULL, 0, IniWatchThread, NULL, 0, NULL))) CloseHandle(t);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        // Nothing but thread creation under the loader lock (the Mouse Fix
        // rule): config I/O, LoadLibrary and hooking all run in InitThread.
        DisableThreadLibraryCalls(h);
        g_files.module = h;
        // vtable detours and resident threads: this module must never unload
        HMODULE pin = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           (LPCSTR)&g_files.module, &pin);
        HANDLE t = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
