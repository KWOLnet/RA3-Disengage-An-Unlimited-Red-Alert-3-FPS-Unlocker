#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <d3d9.h>
#include <cstdint>
#include <cstdio>
#include <share.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <atomic>
#include <vector>
#include <unordered_map>
#include <intrin.h>
#include "effect_probe.h"
#include "frame_limit.h"
#include "network_frames.h"

// Addresses below belong exclusively to the 1.12 image checked by install.py.
namespace {
template<class T> T& game(uintptr_t address) { return *reinterpret_cast<T*>(address); }
template<class T> T& field(void* object, size_t offset) {
    return *reinterpret_cast<T*>(static_cast<char*>(object) + offset);
}
using Scene = bool (__thiscall*)(void*, DWORD, int);
using Update = void (__thiscall*)(void*);
using Sync = void (__cdecl*)(unsigned);
using Fence = void (__cdecl*)();
const auto scene = reinterpret_cast<Scene>(0x005FD350);
const auto syncW3D = reinterpret_cast<Sync>(0x00936910);
const auto syncAnimation = reinterpret_cast<Sync>(0x0099BF90);
const auto fence = reinterpret_cast<Fence>(0x0099F970);

LONGLONG frequency, nextTick, lastReport;
unsigned tickRemainder, updates, normalScenes, extraScenes;
volatile LONG presents;
DWORD previousLogic, previousClient;
void* previousWorld;
FILE* logFile;
bool stock, active, usedScene;
bool networkTiming;
NetworkFrames netFrames;
float networkAlpha;
DWORD lastSceneMs;
void* replayReader;
unsigned replayHorizon;
bool nativeCamera;
void* sceneDisplay;
unsigned stockClock, previousVisualTime;
int stockClockStep;
float stockPhase;
LONGLONG now() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}
unsigned imageFrameLimit() {
    const auto* base=reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS32*>(base+dos->e_lfanew);
    const auto* sections=IMAGE_FIRST_SECTION(nt);
    for (unsigned i=0;i<nt->FileHeader.NumberOfSections;++i) {
        const auto& s=sections[i];
        if (std::memcmp(s.Name,".ra3fps",8)) continue;
        const auto size=nt->OptionalHeader.SizeOfImage;
        if (s.VirtualAddress>size || s.Misc.VirtualSize>size-s.VirtualAddress) return 0;
        return frame_limit::read(base+s.VirtualAddress,s.Misc.VirtualSize);
    }
    return 0;
}
LONGLONG framePeriod() {
    static const LONGLONG period=[]() -> LONGLONG {
        unsigned fps=imageFrameLimit();
        if (!fps) return 0;
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        return (hz.QuadPart+fps-1)/fps;
    }();
    return period;
}
std::atomic<LONGLONG> nextPresent{0}, extraPresentTarget{0};
LONGLONG retryExtraAfter;

void waitUntil(LONGLONG target) {
    struct Timer {
        HANDLE handle=CreateWaitableTimerExW(nullptr,nullptr,2 /* high resolution */,TIMER_ALL_ACCESS);
        ~Timer(){if (handle) CloseHandle(handle);}
    };
    static thread_local Timer timer;
    for (;;) {
        const auto left=target-now();
        if (left<=0) return;
        // Leave a short margin for wake-up jitter. Only the optional render path
        // can wait here in network play; its target lies inside the native wait.
        if (left>frequency/1000 && timer.handle) {
            LARGE_INTEGER delay;
            delay.QuadPart=-(left*10000000/frequency-2000);
            if (SetWaitableTimer(timer.handle,&delay,0,nullptr,nullptr,FALSE)) {
                WaitForSingleObject(timer.handle,INFINITE);
                continue;
            }
        }
        if (!timer.handle && left>frequency/500) Sleep(1);
        else SwitchToThread();
    }
}
bool admitPresent(NetworkFrames::Pass pass) {
    const auto period=framePeriod();
    if (!period) return pass!=NetworkFrames::extra || netFrames.canSwap(pass,now(),0,frequency);
    auto due=nextPresent.load();
    auto at=now();
    if (!netFrames.canSwap(pass,at,due,frequency)) return false;
    if (at<due && !netFrames.hasPriority(pass,at,due,period)) {
        if (due!=extraPresentTarget.load()) return false;
        waitUntil(due);
        at=now();
        if (!netFrames.canSwap(pass,at,0,frequency)) return false;
    }
    // Reserve on the presenting thread. An ordinary scene or fast-forward
    // that arrives early can finish immediately and advance the game clock.
    const auto next=netFrames.nextSlot(pass,at,due,period);
    return nextPresent.compare_exchange_strong(due,next);
}
LONGLONG renderLead(LONGLONG period) {
    return std::min<LONGLONG>(period/2,frequency*std::max<DWORD>(1,lastSceneMs)/1000);
}
struct Transform { float m[12]; };
using SetTransform = int (__thiscall*)(void*, const Transform*);
using BlendTransform = void (__cdecl*)(const Transform*, const Transform*, float, Transform*);
const auto setTransform = reinterpret_cast<SetTransform>(0x0099D300);
const auto blendTransform = reinterpret_cast<BlendTransform>(0x0099AF30);
const auto getActiveCamera = reinterpret_cast<void* (__thiscall*)(void*)>(0x009130A0);
struct CameraSamples {
    void* object;
    Transform from, to;
    bool moving;
    void sample(void* camera) {
        if (!camera) { object = nullptr; moving = false; return; }
        const Transform& live = field<Transform>(camera, 0x34);
        from = object == camera ? to : live;
        to = live;
        object = camera;
        float squared = 0;
        for (int k : {3, 7, 11}) {
            const float d = to.m[k] - from.m[k];
            squared += d*d;
        }
        // A minimap jump or a cut must arrive in one frame.
        moving = squared < 700.0f*700.0f && std::memcmp(&from, &to, sizeof(to)) != 0;
    }
};
CameraSamples cameras[2];
unsigned variedCameraFrames;
volatile LONG captureMoving;
FILE* probeFile;
unsigned captured;
std::atomic<bool> extraPass{false};
std::atomic<bool> renderingScene{false};
std::atomic<unsigned> updateSerial{0};
std::atomic<float> presentationAlpha{1.0f};
volatile LONG poseSamples, fractionalPoses, rootSamples;
bool fixedProbe;
FILE* boneFile;
FILE* effectsLog;
FILE* dynamicsLog;
FILE* displayLog;
FILE* selectionLog;
HWND gameWindow;
unsigned testForwardFrom,testForwardTo;
bool traceTransforms;
void initializeEffects();

bool drawScene(void* display, DWORD stamp, int flags, bool ordinary) {
    void* manager = game<void*>(0x00CEBCE0);
    void* view = game<void*>(0x00CDB7B4);
    void* activeCam = manager ? getActiveCamera(manager) : nullptr;
    void* tacticalCam = view ? static_cast<char*>(view) + 0x11c : nullptr;
    void* objects[] = {activeCam, tacticalCam != activeCam ? tacticalCam : nullptr};
    const auto start=now();
    const auto sampleTime=ordinary ? start : std::max(start,extraPresentTarget.load());
    const float alpha = networkTiming ? (netFrames.latest ? 1.0f : networkAlpha) :
        float(std::clamp(1.0-double(nextTick-sampleTime)*30.0/frequency, 0.0, 1.0));
    Transform saved[2];
    bool applied[2] = {};
    for (int i=0; i<2; ++i) {
        auto& s = cameras[i];
        if (ordinary) s.sample(objects[i]);
        if (!nativeCamera && active && objects[i] && s.object == objects[i] && s.moving) {
            saved[i] = field<Transform>(objects[i], 0x34);
            Transform shown;
            blendTransform(&s.from, &s.to, alpha, &shown);
            setTransform(objects[i], &shown);
            applied[i] = true;
        }
    }
    if (applied[0] || applied[1]) ++variedCameraFrames;
    if (probeFile) InterlockedExchange(&captureMoving, fixedProbe ? !(cameras[0].moving || cameras[1].moving) : (cameras[0].moving || cameras[1].moving));
    presentationAlpha.store(alpha, std::memory_order_relaxed);
    renderingScene.store(true,std::memory_order_release);
    // The order renderer subtracts clientDt / fadeDuration on submission, both
    // for line segments and for retiring marker decals. Only ordinary scenes
    // own that step. The render fence covers the lifetime of the override.
    void* orderSettings=ordinary ? nullptr : game<void*>(0x00CE1398);
    float fadeDuration=0;
    if (orderSettings) {
        fadeDuration=field<float>(orderSettings,4);
        field<float>(orderSettings,4)=std::numeric_limits<float>::infinity();
    }
    // The terrain renderer caches tiles for the last culled frustum. Changing
    // the camera matrix alone leaves that cache at the previous position.
    void* terrain = applied[0] ? game<void*>(0x00CE9C40) : nullptr;
    if (terrain) field<BYTE>(terrain,0x28) = 1;
    bool result = scene(display, stamp, flags);
    if (active && game<BYTE>(0x00CE136C)) fence();
    if (orderSettings && orderSettings==game<void*>(0x00CE1398))
        field<float>(orderSettings,4)=fadeDuration;
    renderingScene.store(false,std::memory_order_release);
    for (int i=1; i>=0; --i)
        if (applied[i]) setTransform(objects[i], &saved[i]);
    if (terrain && terrain==game<void*>(0x00CE9C40)) field<BYTE>(terrain,0x28) = 1;
    if (networkTiming || framePeriod()) lastSceneMs=static_cast<DWORD>((1000*(now()-start)+frequency-1)/frequency);
    return result;
}
void initialize() {
    LARGE_INTEGER value;
    QueryPerformanceFrequency(&value);
    frequency = value.QuadPart;
    initializeEffects();
    wchar_t path[MAX_PATH];
    stock = GetEnvironmentVariableW(L"RA3_FRAME_STOCK", path, MAX_PATH) == 1 && path[0] == L'1';
    nativeCamera = stock || (GetEnvironmentVariableW(L"RA3_FRAME_NATIVE_CAMERA", path, MAX_PATH) == 1 && path[0] == L'1');
    fixedProbe = GetEnvironmentVariableW(L"RA3_FRAME_FIXED_PROBE", path, MAX_PATH) == 1 && path[0] == L'1';
    DWORD p = GetEnvironmentVariableW(L"RA3_FRAME_PROBE", path, MAX_PATH);
    if (p && p < MAX_PATH) probeFile = _wfsopen(path, L"wb", _SH_DENYWR);
    p = GetEnvironmentVariableW(L"RA3_FRAME_BONES", path, MAX_PATH);
    if (p && p < MAX_PATH) boneFile = _wfsopen(path,L"w",_SH_DENYWR);
    if (boneFile) fputs("tick,extra,rig,clip,id8,id12,id16,mode,raw,shown,x,y,z,bones,bonehash\n",boneFile);
    DWORD n = GetEnvironmentVariableW(L"RA3_FRAME_LOG", path, MAX_PATH);
    if (n && n < MAX_PATH && (logFile = _wfsopen(path, L"w", _SH_DENYWR))) {
        fputs("seconds,update_calls,client_frames,logic_frames,normal_scenes,extra_scenes,presents,logic_frame,mode,camera_blends,extra_clip_evaluations,extra_fractional_poses,extra_root_samples\n", logFile);
        fflush(logFile);
    }
}
void advanceDeadline() {
    nextTick += frequency / 30;
    tickRemainder += static_cast<unsigned>(frequency % 30);
    if (tickRemainder >= 30) { ++nextTick; tickRemainder -= 30; }
}
void paceLocalFastForward(void* globals) {
    static void* lastStream;
    static unsigned previousFrame;
    static LONGLONG deadline;
    void* recorder=game<void*>(0x00CE2FD0);
    void* world=game<void*>(0x00CD8CE4);
    void* stream=recorder && field<int>(recorder,0x24)==1 ? field<void*>(recorder,7016+112) : nullptr;
    // One opt-in seek for replay timing QA. Use the recorder's own stop-at-frame
    // field, so its ordinary command handler exits fast-forward on the target frame.
    if (testForwardTo && globals && stream && world && field<int>(stream,4)==1 &&
        field<unsigned>(world,0x50)>=testForwardFrom) {
        if (field<unsigned>(world,0x50)<testForwardTo && !field<BYTE>(globals,0x50)) {
            field<unsigned>(recorder,7016+1200)=testForwardTo;
            field<BYTE>(globals,0x50)=1;
        }
        testForwardTo=0;
    }
    if (stock || !globals || !field<BYTE>(globals,0x50) || !world || !stream ||
        field<int>(stream,4)!=1 || !field<void*>(stream,56) || field<int>(stream,136)!=2) {
        lastStream=nullptr;
        return;
    }
    // The stock replay reader requests 15 * stream speed records per second.
    // Bound consumption to that clock as well when normal-speed prefetch has
    // already queued packets that would otherwise play at CPU speed.
    const int speed=field<int>(stream,2960);
    if (speed<=0) { lastStream=nullptr; return; }
    const unsigned frame=field<unsigned>(world,0x50);
    LONGLONG at=now();
    if (stream!=lastStream || frame<previousFrame || frame-previousFrame>2 || at-deadline>frequency/4) {
        lastStream=stream; previousFrame=frame; deadline=at; return;
    }
    if (frame==previousFrame) return;
    const LONGLONG step=frequency/(15LL*speed);
    deadline=std::max(deadline+step*(frame-previousFrame),at-step);
    previousFrame=frame;
    while (at<deadline) {
        const auto ms=(deadline-at)*1000/frequency;
        if (ms>1) Sleep(static_cast<DWORD>(ms-1)); else SwitchToThread();
        at=now();
    }
}
void sample(void* world) {
    if (!logFile) return;
    const LONGLONG at = now();
    void* client = game<void*>(0x00CDB750);
    DWORD cf = client ? reinterpret_cast<DWORD (__thiscall*)(void*)>(
        field<void**>(client, 0)[0x74 / 4])(client) : 0;
    DWORD lf = world ? field<DWORD>(world, 0x50) : 0;
    if (!lastReport || previousWorld != world || cf < previousClient || lf < previousLogic) {
        InterlockedExchange(&presents, 0);
    } else if (at - lastReport < frequency * 2) {
        return;
    } else {
        fprintf(logFile, "%.6f,%u,%lu,%lu,%u,%u,%ld,%lu,%d,%u,%ld,%ld,%ld\n",
            double(at-lastReport)/frequency, updates, cf-previousClient, lf-previousLogic,
            normalScenes, extraScenes, InterlockedExchange(&presents, 0), lf,
            world ? field<int>(world, 0x148) : -1, variedCameraFrames,
            InterlockedExchange(&poseSamples,0), InterlockedExchange(&fractionalPoses,0),
            InterlockedExchange(&rootSamples,0));
        fflush(logFile);
    }
    lastReport = at; previousWorld = world; previousClient = cf; previousLogic = lf;
    updates = normalScenes = extraScenes = variedCameraFrames = 0;
}
void drawBetween(void* engine, double alpha, bool held=false) {
    if ((!usedScene && !held) || !sceneDisplay || game<void*>(0x00CDB71C) != sceneDisplay) {
        Sleep(1);
        return;
    }
    if (game<BYTE>(0x00CE136C)) fence();
    float& phase = field<float>(engine, 0x60);
    const float saved = phase;
    const int ms = game<int>(0x00CE176C);
    void* client = game<void*>(0x00CDB750);
    void* world = game<void*>(0x00CD8CE4);
    bool moving = client && world && !field<DWORD>(world, 0x15c);
    const unsigned w3dNow = game<unsigned>(0x00CF1B0C);
    const unsigned w3dPrevious = game<unsigned>(0x00CF1B10);
    const unsigned animNow = game<unsigned>(0x00D075CC);
    const unsigned animPrevious = game<unsigned>(0x00D075C8);
    if (held) {
        phase=stockPhase;
        game<unsigned>(0x00CF1B10)=w3dNow;
        game<unsigned>(0x00D075C8)=animNow;
    } else if (moving && ms > 0 && stockClockStep > 0) {
        // The update after the stock draw can roll the four-point history forward.
        // Express the extra sample in the *current* history and leave simulation state intact.
        phase = networkTiming && netFrames.latest ? stockPhase :
            std::clamp(saved - 0.5f + static_cast<float>(alpha * 0.5), 0.0f, 1.0f);
        const unsigned visualTime = stockClock + static_cast<unsigned>(alpha * ms);
        game<unsigned>(0x00CF1B0C) = previousVisualTime;
        game<unsigned>(0x00D075CC) = previousVisualTime;
        syncW3D(visualTime);
        syncAnimation(visualTime);
        previousVisualTime = visualTime;
    } else {
        phase = stockPhase;
    }
    extraPass.store(true, std::memory_order_release);
    drawScene(sceneDisplay, timeGetTime(), 0, false);
    extraPass.store(false, std::memory_order_release);
    phase = saved;
    game<unsigned>(0x00CF1B0C) = w3dNow;
    game<unsigned>(0x00CF1B10) = w3dPrevious;
    game<unsigned>(0x00D075CC) = animNow;
    game<unsigned>(0x00D075C8) = animPrevious;
    ++extraScenes;
}
bool usesNetworkTiming() {
    // Use the same session pointer the native main loop tests. A world-mode
    // filter would incorrectly drop native pacing during session transitions.
    return game<void*>(0x00CE3A8C)!=nullptr;
}
void drawAtLimit(void* engine,double alpha,LONGLONG due,LONGLONG period,bool held=false) {
    extraPresentTarget.store(due);
    const auto start=now();
    drawBetween(engine,alpha,held);
    extraPresentTarget.store(0);
    // A minimized or incomplete scene can return without calling Present.
    retryExtraAfter=nextPresent.load()==due ? start+period : 0;
}
} // namespace

extern "C" void __fastcall FrameUpdate(void* engine) {
    if (!frequency) initialize();
    void* globals = game<void*>(0x00CE2FA8);
    paceLocalFastForward(globals);
    // Keep the original fast-forward and shutdown paths.
    active = !stock && globals && !field<BYTE>(globals, 0x50) && !field<BYTE>(engine, 0x28);
    networkTiming=usesNetworkTiming();
    netFrames.bind(active ? game<void*>(0x00CE3A8C) : nullptr, game<void*>(0x00CD8CE4));
    networkAlpha=0.0f;
    if (active && !networkTiming) {
        LONGLONG at = now();
        if (!nextTick || at-nextTick > frequency/4) { nextTick = at; tickRemainder = 0; }
        const auto period=framePeriod();
        while (at < nextTick) {
            const auto due=period ? nextPresent.load() : 0;
            if (period) {
                const auto start=std::max(retryExtraAfter,due-renderLead(period));
                if (due>=nextTick || at<start) {
                    waitUntil(due>=nextTick ? nextTick : std::min(nextTick,start));
                    at=now();
                    continue;
                }
            }
            const double alpha=std::clamp(1.0-double(nextTick-std::max(at,due))*30.0/frequency,0.0,1.0);
            if (period) drawAtLimit(engine,alpha,due,period);
            else drawBetween(engine,alpha);
            at = now();
        }
        advanceDeadline();
    } else {
        nextTick = 0;
    }
    usedScene = false;
    updateSerial.fetch_add(1, std::memory_order_relaxed);
    const auto update = reinterpret_cast<Update>(field<void**>(engine, 0)[0x14 / 4]);
    update(engine);
    networkTiming=usesNetworkTiming(); // A session may start or close during this update.
    ++updates;
    sample(game<void*>(0x00CD8CE4));
}
extern "C" int __cdecl NativeWait() {
    return (!active || networkTiming) && game<BYTE>(0x00CE2F62);
}
extern "C" DWORD __fastcall PollNativeWait(DWORD interval) {
    DWORD at=timeGetTime();
    if (!active || !networkTiming || !interval || !netFrames.connected()
        || netFrames.session!=game<void*>(0x00CE3A8C) || netFrames.world!=game<void*>(0x00CD8CE4)) return at;
    const DWORD elapsed=at-game<DWORD>(0x00CE2F84);
    if (elapsed>=interval || interval-elapsed<=std::max<DWORD>(2,lastSceneMs+1)) return at;
    auto engine=game<void*>(0x00CE2F8C);
    if (!engine) return at;
    const auto period=framePeriod(), stamp=now(), due=period ? nextPresent.load() : 0;
    const bool held=!usedScene;
    if (held) {
        if (!netFrames.canRedrawHeld(field<unsigned>(netFrames.world,0x50),stamp,frequency)
            || !sceneDisplay || sceneDisplay!=game<void*>(0x00CDB71C) || !gameWindow || IsIconic(gameWindow)
            || field<BYTE>(sceneDisplay,213) || field<DWORD>(netFrames.world,0x15c)
            || field<BYTE>(netFrames.world,0x170)) return at;
        auto view=game<void*>(0x00CDB7B4);
        using FrameStride=int (__thiscall*)(void*);
        if (!view || reinterpret_cast<FrameStride>(field<void**>(view,0)[0xa0/4])(view)>1) return at;
    }
    if (period && stamp<std::max(retryExtraAfter,due-renderLead(period))) return at;
    if (!netFrames.beginExtra(stamp,frequency,interval,elapsed,due,period)) return at;
    if (held) {netFrames.heldAt=stamp; netFrames.latest=true;}
    if (period) {
        const auto leadMs=1000.0*std::max<LONGLONG>(0,due-stamp)/frequency;
        networkAlpha=std::clamp(static_cast<float>((elapsed+leadMs)/interval),0.0f,1.0f);
        drawAtLimit(engine,networkAlpha,due,period,held);
    } else {
        networkAlpha=static_cast<float>(elapsed)/interval;
        drawBetween(engine,networkAlpha,held);
    }
    netFrames.endExtra(stamp,now());
    // The native loop compares this fresh time to its original deadline.
    return timeGetTime();
}
extern "C" bool __fastcall StockScene(void* display, void*, DWORD stamp, int flags) {
    const unsigned currentClock=game<unsigned>(0x00CE1388);
    stockClockStep=sceneDisplay==display ? static_cast<int>(currentClock-stockClock) : 0;
    sceneDisplay = display;
    stockClock = currentClock;
    previousVisualTime = stockClock;
    void* engine = game<void*>(0x00CE2F8C);
    stockPhase = engine ? field<float>(engine, 0x60) : 0;
    usedScene = true;
    ++normalScenes;
    if (!active) return scene(display, stamp, flags);
    auto world=game<void*>(0x00CD8CE4);
    netFrames.bind(game<void*>(0x00CE3A8C),world);
    networkTiming=netFrames.connected();
    if (!networkTiming) return drawScene(display,stamp,flags,true);
    const auto start=now();
    netFrames.beginOrdinary(field<unsigned>(world,0x50),start,frequency);
    const bool result=drawScene(display,stamp,flags,true);
    netFrames.endOrdinary(now()-start);
    return result;
}
// Opt-in render verification. Read the middle of the actual game backbuffer before Present.
// Resources are local to each sample so a device reset never retains a default-pool surface.
static void probe(IDirect3DDevice9* device) {
    if (!probeFile || captured >= 220 || !captureMoving) return;
    if (fixedProbe) {
        void* world = game<void*>(0x00CD8CE4);
        if (!world || field<DWORD>(world,0x50) < 150) return;
    }
    constexpr unsigned w=192, h=96;
    IDirect3DSurface9 *src=nullptr, *scaled=nullptr, *ram=nullptr;
    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&src))
        && SUCCEEDED(src->GetDesc(&desc))
        && (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8)
        && SUCCEEDED(device->CreateRenderTarget(w,h,desc.Format,D3DMULTISAMPLE_NONE,0,FALSE,&scaled,nullptr))
        && SUCCEEDED(device->CreateOffscreenPlainSurface(w,h,desc.Format,D3DPOOL_SYSTEMMEM,&ram,nullptr))) {
        RECT rect{LONG(desc.Width/5),LONG(desc.Height/4),LONG(desc.Width*3/5),LONG(desc.Height*3/4)};
        D3DLOCKED_RECT lock{};
        if (SUCCEEDED(device->StretchRect(src,&rect,scaled,nullptr,D3DTEXF_LINEAR))
            && SUCCEEDED(device->GetRenderTargetData(scaled,ram)) && SUCCEEDED(ram->LockRect(&lock,nullptr,D3DLOCK_READONLY))) {
            unsigned char grey[w*h];
            for (unsigned y=0; y<h; ++y) {
                auto* row=static_cast<const BYTE*>(lock.pBits)+y*lock.Pitch;
                for (unsigned x=0; x<w; ++x) grey[y*w+x]=BYTE((row[x*4]+2*row[x*4+1]+row[x*4+2])/4);
            }
            ram->UnlockRect();
            const LONGLONG t=now();
            fwrite(&t,sizeof(t),1,probeFile);
            fwrite(grey,1,sizeof(grey),probeFile);
            if (++captured % 20 == 0) fflush(probeFile);
        }
    }
    if (ram) ram->Release();
    if (scaled) scaled->Release();
    if (src) src->Release();
}
extern "C" HRESULT __stdcall GamePresent(IDirect3DDevice9* device) {
    const auto pass=netFrames.pass.load();
    if (!admitPresent(pass) && device->TestCooperativeLevel()==D3D_OK) return D3D_OK;
    static IDirect3DDevice9* windowDevice;
    if (device!=windowDevice || !gameWindow) {
        D3DDEVICE_CREATION_PARAMETERS params{};
        if (SUCCEEDED(device->GetCreationParameters(&params))) {
            gameWindow=params.hFocusWindow;
            windowDevice=device;
        }
    }
    // Optional launch verification, including presents that precede engine updates.
    static FILE* startup=[]()->FILE* {
        wchar_t path[MAX_PATH]; DWORD n=GetEnvironmentVariableW(L"RA3_FRAME_STARTUP_LOG",path,MAX_PATH);
        if(!n || n>=MAX_PATH) return nullptr;
        FILE* f=_wfsopen(path,L"w",_SH_DENYWR);
        if(f) fputs("process_ms,world_frame,active,client_tick,backbuffer_w,backbuffer_h,white,black,range\n",f);
        return f;
    }();
    static ULONGLONG next;
    if (startup && GetTickCount64()>=next) {
        next=GetTickCount64()+100;
        FILETIME born,exit,kernel,user,sys;
        GetProcessTimes(GetCurrentProcess(),&born,&exit,&kernel,&user);
        GetSystemTimeAsFileTime(&sys);
        ULARGE_INTEGER t0,t1; t0.LowPart=born.dwLowDateTime;t0.HighPart=born.dwHighDateTime;
        t1.LowPart=sys.dwLowDateTime;t1.HighPart=sys.dwHighDateTime;
        const auto elapsed=(t1.QuadPart-t0.QuadPart)/10000;
        IDirect3DSurface9 *src=nullptr,*scaledSurface=nullptr,*cpu=nullptr;
        D3DSURFACE_DESC d{}; int white=0,black=0,range=-1;
        if(SUCCEEDED(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&src)) && SUCCEEDED(src->GetDesc(&d)) &&
           (d.Format==D3DFMT_X8R8G8B8 || d.Format==D3DFMT_A8R8G8B8) &&
           SUCCEEDED(device->CreateRenderTarget(24,16,d.Format,D3DMULTISAMPLE_NONE,0,FALSE,&scaledSurface,nullptr)) &&
           SUCCEEDED(device->CreateOffscreenPlainSurface(24,16,d.Format,D3DPOOL_SYSTEMMEM,&cpu,nullptr)) &&
           SUCCEEDED(device->StretchRect(src,nullptr,scaledSurface,nullptr,D3DTEXF_LINEAR)) &&
           SUCCEEDED(device->GetRenderTargetData(scaledSurface,cpu))) {
            D3DLOCKED_RECT bits{};
            if(SUCCEEDED(cpu->LockRect(&bits,nullptr,D3DLOCK_READONLY))) {
                int lo=255,hi=0;
                for(int y=0;y<16;++y) for(int x=0;x<24;++x) {
                    auto rgb=static_cast<BYTE*>(bits.pBits)+y*bits.Pitch+4*x;
                    int v=(rgb[0]+rgb[1]+rgb[2])/3;
                    lo=std::min(lo,v);hi=std::max(hi,v);white+=(v>=245);black+=(v<=10);
                }
                cpu->UnlockRect();range=hi-lo;
            }
        }
        if(cpu)cpu->Release();if(scaledSurface)scaledSurface->Release();if(src)src->Release();
        auto world=game<void*>(0x00CD8CE4);
        fprintf(startup,"%llu,%u,%d,%u,%u,%u,%d,%d,%d\n",elapsed,world?field<unsigned>(world,0x50):0,
                int(active),updateSerial.load(),d.Width,d.Height,white,black,range);
        fflush(startup);
        if(elapsed>15000){ fclose(startup);startup=nullptr; }
    }
    if (probeFile) probe(device);
    if(effect_probe::length) effect_probe::present(device);
    const auto start=pass!=NetworkFrames::idle ? now() : 0;
    HRESULT hr = device->Present(nullptr, nullptr, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        InterlockedIncrement(&presents);
        if (start) netFrames.presented(pass,now()-start);
    }
    return hr;
}

// This is the first 40 bytes of the native playback controller. The skeleton sampler
// consumes these two clip references, two floating frame numbers and the blend weight.
struct Playback {
    void* clip[2];
    float frame[2], weight;
    int mode;
    float target, direction, rate;
    unsigned stamp;
};
static_assert(sizeof(Playback) == 40);
using Advance = void (__thiscall*)(Playback*);
using Bones = int (__thiscall*)(Playback*, void*, void*);
static const auto advancePlayback = reinterpret_cast<Advance>(0x0099D140);
static const auto buildBones = reinterpret_cast<Bones>(0x009B5280);

extern "C" void __fastcall AdvancePose(Playback* live) {
    if (!extraPass.load(std::memory_order_acquire)) advancePlayback(live);
}
struct FramePair {
    Playback* owner;
    unsigned tick;
    void* clip[2];
    float from[2], to[2];
    unsigned changed[2], span[2];
};
static thread_local FramePair recent[4096];

namespace {
using SetBone = void (__thiscall*)(void*,int,const Transform*);
const auto setBone = reinterpret_cast<SetBone>(0x0099F610);
struct DockPose {
    void* rig{};
    void* overrideData{};
    int bone{};
    unsigned changed{}, span{};
    Transform from{},to{};
};
DockPose docks[1024];
DockPose& dockFor(void* rig) {
    const auto key=reinterpret_cast<uintptr_t>(rig);
    return docks[((key>>4)^(key>>14))&1023];
}
BYTE* boneOverride(void* rig,int bone) {
    auto first=field<BYTE*>(rig,8),end=field<BYTE*>(rig,12);
    return first && bone>0 && bone<(end-first)/72 ? field<BYTE*>(first+bone*72,68) : nullptr;
}
struct DisplayDock {
    void* rig;
    BYTE* overrideData{};
    float original[7];
    DisplayDock(void* skeleton, unsigned source):rig(skeleton) {
        if (!rig || !active || !renderingScene.load()) return;
        auto& s=dockFor(rig);
        if (s.rig!=rig || !s.span) return;
        const auto tick=updateSerial.load();
        const auto age=tick-s.changed;
        if (age>s.span) return;
        const float phase=std::min(1.0f,(age+presentationAlpha.load())/s.span);
        if (phase>=1) return;
        auto data=boneOverride(rig,s.bone);
        if (!data || s.overrideData!=data) return;
        Transform shown;
        blendTransform(&s.from,&s.to,phase,&shown);
        overrideData=data;
        std::memcpy(original,data,sizeof(original));
        setBone(rig,s.bone,&shown);
        if (displayLog) {
            auto first=field<BYTE*>(rig,8),end=field<BYTE*>(rig,12);
            unsigned signature=2166136261u;
            for (auto p=first;p<end;p+=72) signature=(signature^field<unsigned>(p,0))*16777619u;
            fprintf(displayLog,"dock,%u,%u,%p,%08X,%d,%u,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n",
                    tick,source,rig,signature,s.bone,s.span,phase,s.from.m[0],s.from.m[4],s.to.m[0],s.to.m[4],shown.m[0],shown.m[4]);
        }
    }
    ~DisplayDock() {
        if (overrideData) {
            std::memcpy(overrideData,original,sizeof(original));
            field<BYTE>(rig,48)=1;
        }
    }
};
}

extern "C" void __fastcall DockBone(void* rig,void*,int bone,const Transform* m) {
    setBone(rig,bone,m);
    auto& s=dockFor(rig);
    const auto tick=updateSerial.load();
    auto data=boneOverride(rig,bone);
    if (!active || s.rig!=rig || s.bone!=bone || s.overrideData!=data) {
        s={rig,data,bone,tick,0,*m,*m};
    } else if (std::memcmp(m,&s.to,sizeof(*m))) {
        const unsigned gap=tick-s.changed;
        s.from=s.to; s.to=*m;
        s.span=gap>=1 && gap<=4 ? gap : 2;
        s.changed=tick;
    }
}
extern "C" char __fastcall ReadDisplayBone(void* module,void*,int bone,void* pos,void* m) {
    auto model=field<BYTE*>(module,12);
    DisplayDock display(model?model+116:nullptr,1);
    return reinterpret_cast<char (__thiscall*)(void*,int,void*,void*)>(0x008E9A60)(module,bone,pos,m);
}

extern "C" int __fastcall BuildPose(Playback* live, void*, void* skeleton, void* transform) {
    DisplayDock display(skeleton,0);
    if (!active || !live->clip[0] || !renderingScene.load(std::memory_order_acquire))
        return buildBones(live, skeleton, transform);
    const bool extra = extraPass.load(std::memory_order_acquire);
    Playback shown = *live;
    if (live->mode != 0) {
        // Evaluate on a copy. Returning the render clock to its ordinary value must
        // never make a live playback controller see a negative unsigned time delta.
        if (extra && static_cast<int>(game<unsigned>(0x00D075CC) - shown.stamp) >= 0)
            advancePlayback(&shown);
    } else {
        // Client-authored poses explicitly set frame numbers, including construction
        // and idle transitions. Interpolate consecutive samples only within one clip.
        uintptr_t key = reinterpret_cast<uintptr_t>(live);
        FramePair& s = recent[((key >> 4) ^ (key >> 15)) & 4095];
        unsigned tick = updateSerial.load(std::memory_order_relaxed);
        if (!extra && (s.tick != tick || s.owner != live)) {
            for (int i=0; i<2; ++i) {
                const bool continuous=s.owner==live && s.tick+1==tick && s.clip[i]==live->clip[i];
                if (!continuous) {
                    s.from[i]=s.to[i]=live->frame[i]; s.changed[i]=tick; s.span[i]=1;
                } else if (s.to[i]!=live->frame[i]) {
                    // Some destruction clips are keyed by a logic step (two client
                    // updates). Continue drawing across the quiet tick as well.
                    const auto gap=std::clamp(tick-s.changed[i],1u,4u);
                    const float previousPhase=std::min(1.0f,float(tick-s.changed[i])/s.span[i]);
                    const float previousShown=s.from[i]+(s.to[i]-s.from[i])*previousPhase;
                    const bool jump=std::abs(live->frame[i]-s.to[i])>3.0f*gap;
                    s.from[i]=jump?live->frame[i]:previousShown;
                    s.to[i]=live->frame[i]; s.span[i]=gap;s.changed[i]=tick;
                }
                s.clip[i] = live->clip[i];
            }
            s.owner=live; s.tick=tick;
        }
        if (s.owner==live && s.tick==tick) {
            const auto a = presentationAlpha.load(std::memory_order_relaxed);
            for (int i=0; i<2; ++i)
                if (s.clip[i] == live->clip[i]) {
                    const float phase=std::min(1.0f,(tick-s.changed[i]+a)/s.span[i]);
                    shown.frame[i]=s.from[i]+(s.to[i]-s.from[i])*phase;
                }
        }
    }
    if (extra && logFile) {
        InterlockedIncrement(&poseSamples);
        if (std::abs(shown.frame[0] - live->frame[0]) > 0.0001f ||
            std::abs(shown.frame[1] - live->frame[1]) > 0.0001f) InterlockedIncrement(&fractionalPoses);
    }
    int result = buildBones(&shown, skeleton, transform);
    if (boneFile) {
        void* world=game<void*>(0x00CD8CE4);
        const unsigned lf=world ? field<unsigned>(world,0x50) : 0;
        if (lf>=145 && lf<230) {
            const auto first=field<BYTE*>(skeleton,8), end=field<BYTE*>(skeleton,12);
            const unsigned count=unsigned((end-first)/72);
            unsigned hash=2166136261u;
            for (unsigned i=1;i<count;++i)
                for (int j=36;j<68;j+=4) {
                    hash ^= field<unsigned>(first+i*72,j);
                    hash *= 16777619u;
                }
            const auto& m=static_cast<Transform*>(transform)->m;
            fprintf(boneFile,"%u,%d,%p,%p,%08X,%08X,%08X,%d,%.5f,%.5f,%.2f,%.2f,%.2f,%u,%08X\n",
                    updateSerial.load(),int(extra),live,shown.clip[0],field<unsigned>(shown.clip[0],8),
                    field<unsigned>(shown.clip[0],12),field<unsigned>(shown.clip[0],16),
                    shown.mode,live->frame[0],shown.frame[0],m[3],m[7],m[11],count,hash);
        }
    }
    return result;
}

namespace {
struct RootPair {
    void* owner{};
    unsigned id{}, tick{};
    Transform from{}, to{};
    bool moving{};
};
RootPair rootPairs[16384];
thread_local void* currentDrawable;
const Transform* sampleRoot(void* d, bool capture) {
    using Get = const Transform* (__thiscall*)(void*);
    const Transform* raw=reinterpret_cast<Get>(0x00528C60)(d);
    if (!active || !renderingScene.load() || field<int>(d,0x130)==-1) return raw;
    const unsigned id=field<unsigned>(d,0x16c), tick=updateSerial.load();
    auto& s=rootPairs[id & 16383];
    if (capture && !extraPass.load() && (s.owner!=d || s.id!=id || s.tick!=tick)) {
        s.from=(s.owner==d && s.id==id && s.tick+1==tick) ? s.to : *raw;
        s.to=*raw; s.owner=d; s.id=id; s.tick=tick;
        const float x=s.to.m[3]-s.from.m[3], y=s.to.m[7]-s.from.m[7], z=s.to.m[11]-s.from.m[11];
        s.moving=(x*x+y*y+z*z < 160.0f*160.0f) && std::memcmp(&s.from,&s.to,sizeof(s.to))!=0;
        if (!s.moving) s.from=s.to;
    }
    if (s.owner!=d || s.id!=id || s.tick!=tick) return raw;
    if (!s.moving) return &s.to;
    thread_local Transform shown;
    blendTransform(&s.from,&s.to,presentationAlpha.load(),&shown);
    if (logFile && extraPass.load()) InterlockedIncrement(&rootSamples);
    if (effectsLog && traceTransforms && std::abs(s.from.m[11]-s.to.m[11])>0.02f && capture)
        fprintf(effectsLog,"%u,root,%08X,%.5f,%.5f,%.5f,%.5f,%.5f,%d\n",
                tick,id,s.from.m[11],s.to.m[11],shown.m[11],presentationAlpha.load(),raw->m[11],extraPass.load()?1:0);
    return &shown;
}
}
extern "C" const Transform* __fastcall DrawTransform(void* drawable) {
    currentDrawable=drawable;
    return sampleRoot(drawable,true);
}
namespace {
struct Point { float x,y,z; };
struct BeamPoint {
    Point from,to;
    unsigned changed,span;
    Point sample(const Point& native,unsigned tick,float alpha) {
        if (std::memcmp(&to,&native,sizeof(to))) {
            const auto gap=tick-changed;
            const float dx=native.x-to.x,dy=native.y-to.y,dz=native.z-to.z;
            from=dx*dx+dy*dy+dz*dz>160.0f*160.0f ? native : to;
            to=native;
            span=(gap==1 || gap==2) ? gap : 2;
            changed=tick;
        }
        const float t=std::min(1.0f,(tick-changed+alpha)/span);
        return {from.x+(to.x-from.x)*t,from.y+(to.y-from.y)*t,from.z+(to.z-from.z)*t};
    }
};
struct Motion {
    void* particle;
    void* owner;
    unsigned tick;
    Point from,to;
};
struct Undo { Point* position; Point original; };
// A collision only drops interpolation for that particle. Live pointer, owner, update
// serial and current coordinates all have to match before a position is borrowed.
thread_local Motion paths[8192];
thread_local std::vector<Undo> undoPositions;
struct Counts {
    unsigned born{}, calls{}, stepped{}, skipped{}, draws{}, positionSamples{};
    unsigned ordinaryBirths{}, extraBirths{}, visualSamples{};
    void* sampledSystem{};
};
thread_local std::unordered_map<unsigned,Counts> effectCounts;
bool oldEffects;
thread_local unsigned traceTick;
thread_local unsigned barLines;
thread_local void* barOwner;
thread_local Point barDelta;
thread_local void* currentFxSystem;
struct EffectScope {
    void* previous;
    explicit EffectScope(void* system):previous(currentFxSystem) { currentFxSystem=system; }
    ~EffectScope() { currentFxSystem=previous; }
};
void dirtyShaderTime(void* parameter) {
    field<BYTE>(parameter,88)=1;
    void* material=field<void*>(parameter,52);
    field<unsigned>(material,264)|=field<unsigned>(parameter,64);
    field<unsigned>(material,268)|=field<unsigned>(parameter,68);
}
// All emitters of one GPU template may share a vertex buffer. Its first
// submission draws the whole batch, even if the emitters were started apart.
struct SpriteWindow {float lo,hi;};
bool continuousSprite(void* def) {
    const float period=field<float>(def,160);
    const float life=field<float>(def,108);
    return std::isfinite(period) && period>=0 && period==field<float>(def,164) &&
           life>=1 && (life==period || life==period+1) &&
           field<float>(def,172)>=1;
}
bool spriteWindow(void* storage,float period,SpriteWindow& out) {
    auto first=field<void**>(storage,16),end=field<void**>(storage,20);
    if(!first || first==end)return false;
    float newest=-std::numeric_limits<float>::infinity();
    for(auto it=first;it!=end;++it) {
        if(!*it)return false;
        const float life=float(field<unsigned>(*it,40)),expires=field<float>(*it,72);
        if(!std::isfinite(expires) || life<1 || (life!=period && life!=period+1))return false;
        if(expires>newest) {
            const float margin=std::min(1.f,life*.25f);
            newest=expires;out={expires-life+margin,expires-margin};
        }
    }
    return true;
}
void dirtySpritePage(void* particle) {
    auto pool=game<void*>(0x00CE3EE4),list=field<void*>(particle,76);
    if(pool && list)field<BYTE>(field<BYTE*>(pool,28)+16*field<unsigned>(list,8),12)=1;
}
struct SpriteUndo {void* particle;float expiry;};
thread_local std::vector<SpriteUndo> spriteUndo;
struct SpriteDrawClock {
    void* parameter{};
    float* oldSlot{};
    float oldWritable{};
    size_t undoStart=spriteUndo.size();
    explicit SpriteDrawClock(void* system) {
        if (!active) return;
        void* def=field<void*>(system,8);
        if(!def || field<int>(def,80)!=5) return;
        auto p=game<void*>(0x00D075F0);
        auto slot=p?field<float*>(p,76):nullptr;
        auto writable=p?field<float*>(p,80):nullptr;
        if(!slot || !writable) return;
        const bool extra=extraPass.load(std::memory_order_relaxed);
        const float base=float(stockClock*.001);
        float shown=*slot;
        auto storage=field<void*>(system,144);
        if(!storage || field<uintptr_t>(storage,0)!=0x00C1B3A0)return;
        auto group=field<void*>(storage,12);
        auto manager=game<void*>(0x00CE3F04);
        if(group && manager && field<unsigned>(group,36)==field<unsigned>(manager,148))return;
        const float hz=float(game<unsigned>(0x00CAF9D4));
        if(!(hz>0))return;
        if(continuousSprite(def)) {
            auto begin=group?field<void**>(group,8):nullptr;
            auto end=group?field<void**>(group,12):nullptr;
            if(!begin || begin==end){begin=&storage;end=begin+1;}
            const float frame=shown*hz,period=field<float>(def,160);
            SpriteWindow common{-std::numeric_limits<float>::infinity(),std::numeric_limits<float>::infinity()};
            for(auto it=begin;it!=end;++it) {
                SpriteWindow w;
                if(spriteWindow(*it,period,w)) {
                    common.lo=std::max(common.lo,w.lo);common.hi=std::min(common.hi,w.hi);
                }else if(field<void**>(*it,16)!=field<void**>(*it,20)) {
                    common.lo=std::max(common.lo,frame);common.hi=std::min(common.hi,frame);
                }
            }
            if(common.lo<=common.hi) {
                const float safe=std::clamp(frame,common.lo,common.hi);
                if(safe!=frame)shown=safe/hz;
            }else {
                // Some births need a later sample at the same time as other
                // quads need an earlier one. Encode the offset per emitter in
                // the submitted vertices instead of moving the shared clock.
                for(auto it=begin;it!=end;++it) {
                    SpriteWindow w;
                    if(!spriteWindow(*it,period,w))continue;
                    const float shift=frame-std::clamp(frame,w.lo,w.hi);
                    if(!shift)continue;
                    const auto last=field<void**>(*it,20);
                    for(auto entry=field<void**>(*it,16);entry!=last;++entry) {
                        auto& expiry=field<float>(*entry,72);
                        spriteUndo.push_back({*entry,expiry});expiry+=shift;
                        dirtySpritePage(*entry);
                    }
                }
            }
        }else if(field<float>(def,108)<2.f) {
            if(!extra)return;
            shown=base;
        }else if(extra) {
            auto first=field<void**>(storage,16),end=field<void**>(storage,20);
            if(first && end==first+1 && *first) {
                const float expires=field<float>(*first,72);
                if(shown*hz>=expires-.001f && base*hz<=expires+1.f)shown=base;
            }
        }
        if(shown==*slot)return;
        parameter=p;oldSlot=slot;oldWritable=*writable;
        *writable=shown;
        field<float*>(p,76)=writable;
        dirtyShaderTime(p);
    }
    ~SpriteDrawClock() {
        while(spriteUndo.size()>undoStart) {
            const auto& u=spriteUndo.back();
            field<float>(u.particle,72)=u.expiry;
            dirtySpritePage(u.particle);
            spriteUndo.pop_back();
        }
        if(!parameter)return;
        *field<float*>(parameter,80)=oldWritable;
        field<float*>(parameter,76)=oldSlot;
        dirtyShaderTime(parameter);
    }
};
unsigned templateId(void* system) {
    const auto definition=field<void*>(system,8);
    return definition ? field<unsigned>(definition,0x100) : 0;
}
void initializeEffects() {
    wchar_t path[MAX_PATH];
    effect_probe::init();
    DWORD dn=GetEnvironmentVariableW(L"RA3_FRAME_DYNAMICS_LOG",path,MAX_PATH);
    if (dn && dn<MAX_PATH) dynamicsLog=_wfsopen(path,L"w",_SH_DENYWR);
    if (dynamicsLog) fputs("qpc,logic,tick,extra,scene,object,bone,body,bonehash,raw,phase,ax,ay,az,bx,by,bz,x,y,z,r00,r01,r02,sx,sy,name0,name1,name2,name3\n",dynamicsLog);
    dn=GetEnvironmentVariableW(L"RA3_FRAME_DISPLAY_LOG",path,MAX_PATH);
    if (dn && dn<MAX_PATH) displayLog=_wfsopen(path,L"w",_SH_DENYWR);
    dn=GetEnvironmentVariableW(L"RA3_FRAME_SELECTION_LOG",path,MAX_PATH);
    if (dn && dn<MAX_PATH) selectionLog=_wfsopen(path,L"w",_SH_DENYWR);
    if (displayLog) {
        const DWORD n=GetEnvironmentVariableW(L"RA3_FRAME_QA_FORWARD",path,MAX_PATH);
        if (n && n<MAX_PATH && swscanf_s(path,L"%u-%u",&testForwardFrom,&testForwardTo)!=2)
            testForwardTo=0;
    }
    traceTransforms=GetEnvironmentVariableW(L"RA3_FRAME_TRANSFORMS",path,MAX_PATH)==1 && path[0]==L'1';
    oldEffects=GetEnvironmentVariableW(L"RA3_FRAME_OLD_EFFECTS",path,MAX_PATH)==1 && path[0]==L'1';
    DWORD n=GetEnvironmentVariableW(L"RA3_FRAME_EFFECTS_LOG",path,MAX_PATH);
    if (n && n<MAX_PATH) effectsLog=_wfsopen(path,L"w",_SH_DENYWR);
    if(effectsLog) fputs("tick,event,id,a,b,c,d,e,f\n",effectsLog);
}
void nextTrace(unsigned tick) {
    if (!effectsLog || tick==traceTick) return;
    for (const auto& item:effectCounts) {
        const auto& c=item.second;
        fprintf(effectsLog,"%u,fx,%08X,%u,%u,%u,%u,%u,%u\n",traceTick,item.first,c.born,c.calls,c.stepped,c.skipped,c.draws,c.positionSamples);
        if(c.born) fprintf(effectsLog,"%u,births,%08X,%u,%u,0,0,0,0\n",traceTick,item.first,c.ordinaryBirths,c.extraBirths);
    }
    effectCounts.clear();
    traceTick=tick;
    void* world=game<void*>(0x00CD8CE4);
    void* recorder=game<void*>(0x00CE2FD0);
    bool playback=recorder && field<int>(recorder,0x24)==1;
    fprintf(effectsLog,"%u,frame,0,%u,%u,%u,0,0,0\n",tick,world?field<unsigned>(world,0x50):0,
            playback?unsigned(field<BYTE>(recorder,7016+164)):0,replayHorizon);
    barLines=0;
    if ((tick&31)==0) fflush(effectsLog);
}
unsigned motionSlot(void* particle) {
    const auto k=reinterpret_cast<uintptr_t>(particle);
    return ((k>>4)^(k>>16)) & 8191;
}
}

extern "C" int __fastcall LaserScene(void* module) {
    const int result=reinterpret_cast<int (__thiscall*)(void*)>(0x008E8CE0)(module);
    struct Beam { void* module; void* handle; unsigned object,seen; BeamPoint source,target; };
    static thread_local Beam beams[1024];
    const auto key=reinterpret_cast<uintptr_t>(module);
    auto& s=beams[((key>>4)^(key>>14))&1023];
    void* handle=field<void*>(module,32);
    if (!active || !renderingScene.load() || !handle || !field<BYTE>(module,36)) {
        if (s.module==module) s.module=nullptr;
        return result;
    }
    const auto drawable=field<void*>(module,8);
    const auto object=field<unsigned>(drawable,0x16c);
    const auto tick=updateSerial.load();
    const Point a=field<Point>(module,40),b=field<Point>(module,52);
    if (s.module!=module || s.handle!=handle || s.object!=object || tick-s.seen>2)
        s={module,handle,object,tick,{a,a,tick,2},{b,b,tick,2}};
    s.seen=tick;
    const float alpha=presentationAlpha.load();
    const Point start=s.source.sample(a,tick,alpha),end=s.target.sample(b,tick,alpha);
    // The manager owns these submitted vertices. The targeting module retains the
    // raw endpoints and the ordinary visibility, acquisition and release rules.
    field<Point>(handle,4)=start;
    field<Point>(handle,16)=end;
    if (displayLog && (std::memcmp(&s.source.from,&a,sizeof(a)) || std::memcmp(&s.target.from,&b,sizeof(b)))) {
        auto obj=field<void*>(drawable,0x138);
        auto def=obj?field<void*>(obj,4):nullptr;
        fprintf(displayLog,"laser,%u,%u,%u,%08X,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                tick,field<unsigned>(game<void*>(0x00CD8CE4),0x50),object,def?field<unsigned>(def,8):0,
                int(extraPass.load()),a.x,a.y,a.z,b.x,b.y,b.z,start.x,start.y,start.z,end.x,end.y,end.z);
    }
    return result;
}

#include "target_cursor.inl"
namespace {
struct SelectionSurface {
    void* vtable;
    void* binding;
    const RECT* bounds;
    void* lasso;
};
using DrawSelection = int (__thiscall*)(const SelectionSurface*,void*,void*);
const auto drawSelection=reinterpret_cast<DrawSelection>(0x00A7A9E0);

bool selectionCursor(POINT& pos) {
    if (!gameWindow || GetForegroundWindow()!=GetAncestor(gameWindow,GA_ROOT)) return false;
    const int button=GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if (!(GetAsyncKeyState(button)&0x8000)) return false;
    RECT client{};
    if (!GetCursorPos(&pos) || !ScreenToClient(gameWindow,&pos) ||
        !GetClientRect(gameWindow,&client) || client.right<=0 || client.bottom<=0) return false;
    auto display=game<void*>(0x00CDB71C);
    if (!display) return false;
    using Dimension=int (__thiscall*)(void*);
    auto table=field<void**>(display,0);
    const int w=reinterpret_cast<Dimension>(table[17])(display);
    const int h=reinterpret_cast<Dimension>(table[18])(display);
    if (w<=0 || h<=0) return false;
    pos.x=std::clamp<LONG>(MulDiv(pos.x,w,client.right),0,w-1);
    pos.y=std::clamp<LONG>(MulDiv(pos.y,h,client.bottom),0,h-1);
    return true;
}
}

extern "C" int __fastcall SelectionFeedback(const SelectionSurface* live,void*,void* first,void* second) {
    if (!active || !live->bounds) return drawSelection(live,first,second);
    POINT cursor{};
    if (!selectionCursor(cursor)) return drawSelection(live,first,second);
    RECT rect=*live->bounds;
    rect.right=cursor.x;
    rect.bottom=cursor.y;
    SelectionSurface shown=*live;
    shown.bounds=&rect;
    const int result=drawSelection(&shown,first,second);
    if (selectionLog) {
        fprintf(selectionLog,"%lld,%u,%d,%ld,%ld,%ld,%ld,%ld,%ld\n",now(),updateSerial.load(),
                int(extraPass.load()),rect.left,rect.top,live->bounds->right,live->bounds->bottom,rect.right,rect.bottom);
        if (!extraPass.load()) fflush(selectionLog);
    }
    return result;
}

extern "C" int __fastcall FxStep(void* manager) {
    using Step=int (__thiscall*)(void*);
    const bool extra=extraPass.load(std::memory_order_acquire);
    const bool skip=extra && !oldEffects;
    if (effectsLog) {
        nextTrace(updateSerial.load());
        auto& count=effectCounts[0];
        ++count.calls;
        if (skip) ++count.skipped; else ++count.stepped;
    }
    // This call emits, ages and retires particles. The caller still prepares all 47
    // native draw lists, for both the ordinary scene and each extra scene.
    return skip ? 0 : reinterpret_cast<Step>(0x006D1D30)(manager);
}

extern "C" void* __fastcall FxBirth(void* particle,void*,void** systemRef,void* descriptor) {
    if (effectsLog) {
        nextTrace(updateSerial.load());
        if (void* system=*static_cast<void**>(*systemRef)) {
            auto& count=effectCounts[templateId(system)];
            ++count.born;
            if(extraPass.load()) ++count.extraBirths; else ++count.ordinaryBirths;
        }
    }
    using Construct=void* (__thiscall*)(void*,void**,void*);
    return reinterpret_cast<Construct>(0x006C0530)(particle,systemRef,descriptor);
}

extern "C" int __fastcall ParticlePhysics(void* module) {
    using Step=int (__thiscall*)(void*);
    const auto step=reinterpret_cast<Step>(0x006C1040);
    if (!active || oldEffects) return step(module);
    void* particle=field<void*>(module,4);
    Point& pos=field<Point>(particle,0x10);
    const Point from=pos;
    const int result=step(module);
    paths[motionSlot(particle)]={particle,field<void*>(particle,0x34),updateSerial.load(),from,pos};
    return result;
}

extern "C" int __fastcall DrawEffect(void* module,void* system,void* camera,void* frustum,void* counters) {
    EffectScope scope(system);
    SpriteDrawClock sprite(system);
    if(effect_probe::length) {
        const auto& emitter=field<Transform>(system,0xd4);
        const float p[]={emitter.m[3],emitter.m[7],emitter.m[11]};
        effect_probe::mark(templateId(system),field<unsigned>(system,0x94),p,updateSerial.load());
    }
    using Draw=int (__thiscall*)(void*,void*,void*,void*);
    const auto draw=reinterpret_cast<Draw>(field<void**>(module,0)[6]);
    Counts* stats=nullptr;
    if (effectsLog) {
        nextTrace(updateSerial.load());
        stats=&effectCounts[templateId(system)];
        ++stats->draws;
        if (!stats->sampledSystem) stats->sampledSystem=system;
        if (stats->sampledSystem==system && stats->visualSamples<5) {
            // The shader constant written by the native scene from its animation clock.
            void* parameter=game<void*>(0x00D075F0);
            float* seconds=parameter ? field<float*>(parameter,76) : nullptr;
            if (seconds) {
                fprintf(effectsLog,"%u,visual,%08X,%u,%d,%.6f,%u,%u,%u\n",traceTick,templateId(system),
                        field<unsigned>(system,0x94),extraPass.load()?1:0,*seconds,
                        game<unsigned>(0x00D075CC),field<unsigned>(system,0x104),
                        field<unsigned>(field<void*>(system,8),80));
                ++stats->visualSamples;
            }
        }
    }
    void* storage=field<void*>(system,0x90);
    if (!active || oldEffects || !storage || field<uintptr_t>(storage,0)!=0x00C1AF18
        || reinterpret_cast<uintptr_t>(draw)==0x006C21B0)
        return draw(module,camera,frustum,counters);
    const auto tick=updateSerial.load(std::memory_order_relaxed);
    const float alpha=presentationAlpha.load(std::memory_order_relaxed);
    const size_t saved=undoPositions.size();
    auto begin=field<void**>(storage,8), end=field<void**>(storage,12);
    for (auto it=begin;it!=end;++it) {
        void* p=*it;
        if (!p) continue;
        auto& m=paths[motionSlot(p)];
        if (m.tick!=tick || m.particle!=p || m.owner!=field<void*>(p,0x34)) continue;
        Point& pos=field<Point>(p,0x10);
        if (std::memcmp(&pos,&m.to,sizeof(pos)) || !std::memcmp(&m.from,&m.to,sizeof(pos))) continue;
        undoPositions.push_back({&pos,pos});
        pos={m.from.x+(m.to.x-m.from.x)*alpha,m.from.y+(m.to.y-m.from.y)*alpha,m.from.z+(m.to.z-m.from.z)*alpha};
    }
    if(stats) stats->positionSamples+=static_cast<unsigned>(undoPositions.size()-saved);
    // The native module consumes the positions in this submission. The physical step,
    // collision tests and the next draw list always see the unchanged native positions.
    const int result=draw(module,camera,frustum,counters);
    for (size_t i=undoPositions.size(); i>saved; --i) {
        auto& u=undoPositions[i-1];
        *u.position=u.original;
    }
    undoPositions.resize(saved);
    return result;
}

namespace {
float columnDot(const Transform& m,int a,int b){
    return m.m[a]*m.m[b]+m.m[a+4]*m.m[b+4]+m.m[a+8]*m.m[b+8];
}
bool unitBasis(Transform& basis,float (&scale)[3]){
    for(int c=0;c<3;++c){
        scale[c]=std::sqrt(columnDot(basis,c,c));
        if(!(scale[c]>1.e-6f) || !std::isfinite(scale[c]))return false;
        for(int row:{0,4,8})basis.m[row+c]/=scale[c];
    }
    if(std::abs(columnDot(basis,0,1))>.001f || std::abs(columnDot(basis,0,2))>.001f || std::abs(columnDot(basis,1,2))>.001f)return false;
    const auto& m=basis.m;
    const float determinant=m[0]*(m[5]*m[10]-m[6]*m[9])+m[1]*(m[6]*m[8]-m[4]*m[10])+m[2]*(m[4]*m[9]-m[5]*m[8]);
    if(determinant<0){
        scale[0]=-scale[0];
        for(int row:{0,4,8})basis.m[row]=-basis.m[row];
    }
    return true;
}
Transform sampleFxTransform(const Transform& from,const Transform& to,float alpha){
    if(alpha<=0)return from;
    if(alpha>=1)return to;
    Transform a=from,b=to,shown;float sa[3],sb[3];
    if(!unitBasis(a,sa) || !unitBasis(b,sb)){
        // Zero-width and sheared FX cannot be handed to the rotation-only sampler.
        for(int k=0;k<12;++k)shown.m[k]=from.m[k]+(to.m[k]-from.m[k])*alpha;
        return shown;
    }
    // The retail blend expects a rigid basis. RenderObjectDraw authors one scale per local axis.
    blendTransform(&a,&b,alpha,&shown);
    for(int c=0;c<3;++c){
        const float size=sa[c]+(sb[c]-sa[c])*alpha;
        for(int row:{0,4,8})shown.m[row+c]*=size;
    }
    return shown;
}
}

extern "C" int __fastcall DebrisTransform(void* rig,void*,const Transform* native) {
    using Apply=int (__thiscall*)(void*,const Transform*);
    const auto apply=reinterpret_cast<Apply>(0x009B45D0);
    if(!active || !currentFxSystem) return apply(rig,native);
    struct Pair { void* rig; unsigned system,tick; Transform from,to; };
    static thread_local Pair pairs[2048];
    auto& s=pairs[((uintptr_t(rig)>>4)^(uintptr_t(rig)>>16))&2047];
    unsigned tick=updateSerial.load(), id=field<unsigned>(currentFxSystem,0x94);
    if(!extraPass.load() && (s.rig!=rig || s.system!=id || s.tick!=tick)) {
        s.from=(s.rig==rig && s.system==id && s.tick+1==tick)?s.to:*native;
        s.to=*native;s.rig=rig;s.system=id;s.tick=tick;
    }
    if(s.rig!=rig || s.system!=id || s.tick!=tick || !std::memcmp(&s.from,&s.to,sizeof(s.to))) return apply(rig,native);
    const Transform shown=sampleFxTransform(s.from,s.to,presentationAlpha.load());
    if(effectsLog && traceTransforms)
        fprintf(effectsLog,"%u,debris,%08X,%u,%p,%.5f,%.5f,%.5f,%d\n",tick,templateId(currentFxSystem),id,rig,
                s.from.m[11],s.to.m[11],shown.m[11],extraPass.load()?1:0);
    return apply(rig,&shown);
}

namespace {
thread_local void* dynamicsModule;
struct BodySample {
    const Transform* key;
    void* body;
    Transform lastTarget;
    unsigned seen, changed, interval;
};
struct DynamicsVolume {
    Transform local[2];
    int bone;
    void* body;
    Transform previous,current;
};
static_assert(offsetof(DynamicsVolume,previous)==104);
thread_local BodySample bodySamples[4096];
}

extern "C" int __fastcall DynamicsBones(void* module, void*, int force) {
    void* previous=dynamicsModule;
    dynamicsModule=module;
    const int result=reinterpret_cast<int (__thiscall*)(void*,int)>(0x008E8230)(module,force);
    dynamicsModule=previous;
    return result;
}

extern "C" void __cdecl DynamicsBlend(const Transform* from,const Transform* to,float nativePhase,Transform* out) {
    // The dynamics draw module stores two world transforms for each physical bone.
    // They advance on the physics clock, independently of ordinary Drawable motion.
    if (!dynamicsModule || !active || !renderingScene.load()) {
        blendTransform(from,to,nativePhase,out);
        return;
    }
    const auto tick=updateSerial.load(std::memory_order_relaxed);
    const auto address=reinterpret_cast<uintptr_t>(from);
    auto& state=bodySamples[((address>>3)^(address>>15))&4095];
    const auto* volume=reinterpret_cast<const DynamicsVolume*>(
        reinterpret_cast<const BYTE*>(from)-offsetof(DynamicsVolume,previous));
    void* body=volume->body;
    if (state.key!=from || state.body!=body || tick-state.seen>2) {
        state={from,body,*to,tick,tick,2};
    } else if (std::memcmp(to,&state.lastTarget,sizeof(*to))) {
        const unsigned elapsed=tick-state.changed;
        if (elapsed) state.interval=elapsed<=2 ? elapsed : 2;
        state.changed=tick;
        state.lastTarget=*to;
    }
    state.seen=tick;
    const float phase=std::min(1.0f,(tick-state.changed+presentationAlpha.load())/state.interval);
    blendTransform(from,to,phase,out);
    if (dynamicsLog && std::memcmp(from,to,sizeof(*to))) {
        auto drawable=field<void*>(dynamicsModule,8);
        auto rig=field<void*>(dynamicsModule,12);
        const int bone=volume->bone;
        auto boneStart=field<BYTE*>(rig,0x7c),boneEnd=field<BYTE*>(rig,0x80);
        const unsigned hash=bone>0 && bone<(boneEnd-boneStart)/72 ? field<unsigned>(boneStart,72*bone) : 0;
        auto obj=field<void*>(drawable,0x138);
        auto def=obj?field<unsigned*>(obj,4):nullptr;
        const float world[]={out->m[3],out->m[7],out->m[11]};
        int xy[2]={-1,-1};
        if (!reinterpret_cast<int (__cdecl*)(const float*,int*)>(0x005D48E0)(world,xy)) xy[0]=xy[1]=-1;
        const auto logic=field<unsigned>(game<void*>(0x00CD8CE4),0x50);
        fprintf(dynamicsLog,"%lld,%u,%u,%d,1,%u,%d,%p,%08X,%.5f,%.5f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%d,%d,%08X,%08X,%08X,%08X\n",
            now(),logic,tick,int(extraPass.load()),field<unsigned>(drawable,0x16c),bone,body,hash,nativePhase,phase,
            from->m[3],from->m[7],from->m[11],to->m[3],to->m[7],to->m[11],
            world[0],world[1],world[2],out->m[0],out->m[1],out->m[2],xy[0],xy[1],
            def?def[0]:0,def?def[1]:0,def?def[2]:0,def?def[3]:0);
        if (effect_probe::length) effect_probe::mark(0xD1A00000u, static_cast<unsigned>(reinterpret_cast<uintptr_t>(body)),world,tick);
        if ((tick & 15)==0 && !extraPass.load()) fflush(dynamicsLog);
    }
}

extern "C" bool __fastcall SlopePose(void* drawable,void*,float* out) {
    using Calculate=bool (__thiscall*)(void*,float*);
    const auto calculate=reinterpret_cast<Calculate>(0x00532CA0);
    if (!active || !renderingScene.load()) return calculate(drawable,out);
    struct Pair { void* owner; unsigned id,tick; float from[4],to[4]; bool valid; };
    static thread_local Pair slots[8192];
    const unsigned id=field<unsigned>(drawable,0x16c),tick=updateSerial.load();
    auto& s=slots[id&8191];
    if (s.owner!=drawable || s.id!=id || s.tick!=tick) {
        if (extraPass.load()) return false;
        float native[4]{};
        const bool valid=calculate(drawable,native);
        const bool continuous=s.owner==drawable && s.id==id && s.valid && s.tick+1==tick;
        std::memcpy(s.from,continuous?s.to:native,sizeof(native));
        std::memcpy(s.to,native,sizeof(native));
        s.owner=drawable; s.id=id; s.tick=tick; s.valid=valid;
    }
    if (!s.valid) return false;
    const float alpha=presentationAlpha.load();
    for(int i=0;i<4;++i) out[i]=s.from[i]+(s.to[i]-s.from[i])*alpha;
    if (effectsLog && traceTransforms && (std::abs(out[0])+std::abs(out[1])+std::abs(out[3])>0.005f))
        fprintf(effectsLog,"%u,slope,%08X,%d,%.6f,%.6f,%.6f,%.6f,%.6f\n",tick,id,
            extraPass.load()?1:0,out[0],out[1],out[3],s.to[0],s.to[3]);
    return true;
}

extern "C" double __cdecl DrawableJitter(float lo,float hi) {
    const auto native=reinterpret_cast<double (__cdecl*)(float,float)>(0x00600B60);
    if (!active || !currentDrawable || !renderingScene.load()) return native(lo,hi);
    struct Sample { void* owner; unsigned tick,mask; double values[4]; };
    static thread_local Sample samples[8192];
    const auto site=reinterpret_cast<uintptr_t>(_ReturnAddress());
    const unsigned i=site==0x53f271?0:site==0x53f2a9?1:site==0x53f2e1?2:3;
    auto& s=samples[field<unsigned>(currentDrawable,0x16c)&8191];
    const unsigned tick=updateSerial.load();
    if(s.owner!=currentDrawable || s.tick!=tick){s.owner=currentDrawable; s.tick=tick; s.mask=0;}
    if(!(s.mask&(1u<<i))) { s.values[i]=native(lo,hi); s.mask|=1u<<i; }
    return s.values[i];
}

extern "C" double __fastcall EffectCurve(float* distribution) {
    const auto native=reinterpret_cast<double (__thiscall*)(float*)>(0x00600C40);
    if(!active || !currentFxSystem || !renderingScene.load()) return native(distribution);
    // The native GPU material samples four alpha keys. The same key can be used
    // by multiple draw passes for one batch. Preserve that update's random value.
    if(distribution[1]==distribution[2]) return native(distribution);
    struct Key { float* input; void* definition; unsigned tick; double value; };
    static thread_local Key keys[8192];
    void* def=field<void*>(currentFxSystem,8);
    auto& k=keys[((uintptr_t(distribution)>>4)^(uintptr_t(def)>>6))&8191];
    const unsigned t=updateSerial.load();
    if (k.input!=distribution || k.definition!=def || k.tick!=t)
        k={distribution,def,t,native(distribution)};
    if (effectsLog && traceTransforms)
        fprintf(effectsLog,"%u,curve,%08X,%p,%.6f,%.6f,%.6f,%d,0\n",t,templateId(currentFxSystem),
                distribution,k.value,distribution[1],distribution[2],extraPass.load()?1:0);
    return k.value;
}

extern "C" void __fastcall HealthAnchor(void* drawable,void*,Point* out) {
    using Anchor=void (__thiscall*)(void*,Point*);
    reinterpret_cast<Anchor>(0x005277A0)(drawable,out);
    barOwner=drawable;
    barDelta={};
    if (oldEffects || !active || !renderingScene.load()) return;
    const Transform* shown=sampleRoot(drawable,false);
    if(field<int>(drawable,0x130)==-1 || shown==&field<Transform>(drawable,0xf4)) return;
    const auto& root=field<Point>(drawable,0x124);
    barDelta={shown->m[3]-root.x,shown->m[7]-root.y,shown->m[11]-root.z};
    out->x+=barDelta.x; out->y+=barDelta.y; out->z+=barDelta.z;
}

extern "C" int __cdecl ProjectHealth(Point* anchor,int* screen) {
    using Project=int (__cdecl*)(Point*,int*);
    int visible=reinterpret_cast<Project>(0x005D48E0)(anchor,screen);
    if (effectsLog && visible && barOwner) {
        nextTrace(updateSerial.load());
        if (barLines>=120) return visible;
        fprintf(effectsLog,"%u,bar,%08X,%d,%d,%d,%.3f,%.3f,%.3f\n",traceTick,
            field<unsigned>(barOwner,0x16c),extraPass.load()?1:0,screen[0],screen[1],barDelta.x,barDelta.y,barDelta.z);
        if (barDelta.x || barDelta.y || barDelta.z) {
            Point cached{anchor->x-barDelta.x,anchor->y-barDelta.y,anchor->z-barDelta.z};
            int raw[2];
            if (reinterpret_cast<Project>(0x005D48E0)(&cached,raw))
                fprintf(effectsLog,"%u,barCompare,%08X,%d,%d,%d,%d,0,0\n",traceTick,
                    field<unsigned>(barOwner,0x16c),raw[0],raw[1],screen[0],screen[1]);
        }
        ++barLines;
    }
    return visible;
}

extern "C" int __cdecl PumpReplay(void* stream) {
    using Pump=int (__cdecl*)(void*);
    void* recorder=game<void*>(0x00CE2FD0);
    void* world=game<void*>(0x00CD8CE4);
    void* previous=replayReader;
    const auto previousHorizon=replayHorizon;
    if (active && recorder && world && field<int>(recorder,0x24)==1 &&
        field<void*>(recorder,7016+112)==stream && field<int>(stream,4)==1 &&
        field<void*>(stream,56) && field<int>(stream,136)==1) {
        // The playback consumer requests a full high-water window when it underruns.
        // Two more frames cover the strict comparison and the next logic frame.
        replayHorizon=field<unsigned>(world,0x50)+game<unsigned>(0x00CE3178)+2;
        replayReader=stream;
    } else {
        replayReader=nullptr;
    }
    const int result=reinterpret_cast<Pump>(0x0093C990)(stream);
    // A native end-of-file callback can tear down the playback or its file stream.
    if (effectsLog && replayReader && game<void*>(0x00CE2FD0)==recorder &&
        field<void*>(recorder,7016+112)==stream && game<void*>(0x00CD8CE4)==world) {
        fprintf(effectsLog,"%u,replay,0,%u,%u,%u,%u,%u,%u\n",updateSerial.load(),
                field<unsigned>(world,0x50),field<unsigned>(stream,0xb88),
                field<unsigned>(stream,0x58),replayHorizon,
                unsigned(field<BYTE>(recorder,7016+164)),field<unsigned>(stream,0x88));
    }
    replayReader=previous;
    replayHorizon=previousHorizon;
    return result;
}

// Native 1.12 file-reader ABI at 0x93b58b: ESI=stream, EBX=record frame,
// ECX=wall clock, EDI=interval to charge. The following JB consumes our carry.
// Preserve the time base if a queued record arrives ahead of its wall-clock date.
extern "C" __declspec(naked) void ReplayGate() {
    __asm {
        sub ecx, [esi+0b84h]
        cmp esi, dword ptr [replayReader]
        jne originalClock
        // Admit the first frame beyond the horizon too. A sparse local replay must
        // be able to prove that no command exists in the gap.
        mov eax, dword ptr [replayHorizon]
        cmp [esi+0b88h], eax
        ja originalClock
        cmp edi, ecx
        cmova edi, ecx
        clc
        ret
    originalClock:
        cmp ecx, edi
        ret
    }
}

extern "C" unsigned __fastcall ShroudStep(unsigned elapsed,void* grid) {
    // One alpha range per second is the game's authored fade. Carry the part
    // smaller than one alpha unit across draws, in both fade directions.
    static unsigned carry;
    static void* lastGrid;
    if (lastGrid!=grid || !active) { carry=0; lastGrid=grid; }
    const unsigned ms=std::min(elapsed,1000u);
    const unsigned original=elapsed>1000 ? 255u : static_cast<unsigned>(ms*double(game<float>(0x00C0B2AC)));
    unsigned step=original;
    if(active) {
        const unsigned scaled=ms*255+carry;
        step=scaled/1000;
        carry=scaled%1000;
    }
    if(effectsLog && field<int>(grid,0x7c)>0)
        fprintf(effectsLog,"%u,fog,0,%u,%u,%u,%u,%d,%d\n",updateSerial.load(),elapsed,original,
                step,carry,field<int>(grid,0x7c),extraPass.load()?1:0);
    return step;
}
