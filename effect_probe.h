#pragma once
// Optional on-device verification for named replay effects. Disabled unless a tester
// supplies both a folder and a list of native particle template IDs.
namespace effect_probe {
struct Target {
    unsigned asset{}, system{}, count{}, tick{};
    int x{},y{};
    bool marked{};
    FILE* file{};
};
static Target targets[8];
static unsigned length;
static wchar_t directory[MAX_PATH];

inline void init() {
    wchar_t ids[100];
    DWORD n=GetEnvironmentVariableW(L"RA3_FX_CAPTURE_DIR",directory,MAX_PATH);
    if(!n || n>=MAX_PATH) return;
    n=GetEnvironmentVariableW(L"RA3_FX_CAPTURE_IDS",ids,100);
    if(!n || n>=100) return;
    for(wchar_t* p=ids;*p && length<8;) {
        wchar_t* end;
        const unsigned id=wcstoul(p,&end,16);
        if(end==p) break;
        targets[length++].asset=id;
        p=end;if(*p==L',') ++p;
    }
}
inline void mark(unsigned asset, unsigned system, const float* world, unsigned tick) {
    for(unsigned i=0;i<length;++i) {
        auto& t=targets[i];
        if(t.asset!=asset || t.count>=140 || (t.count && system!=t.system)) continue;
        int xy[2];
        if(!reinterpret_cast<int (__cdecl*)(const float*,int*)>(0x005D48E0)(world,xy)) continue;
        t.x=xy[0];t.y=xy[1];t.system=system;t.tick=tick;t.marked=true;
    }
}
inline void present(IDirect3DDevice9* dev) {
    for(unsigned i=0;i<length;++i) {
        auto& t=targets[i];
        if(!t.marked || t.count>=140) continue;
        t.marked=false;
        IDirect3DSurface9 *src=nullptr,*scaled=nullptr,*ram=nullptr;
        D3DSURFACE_DESC d{};
        constexpr int side=96, radius=60;
        if(SUCCEEDED(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&src)) && SUCCEEDED(src->GetDesc(&d)) &&
           (d.Format==D3DFMT_X8R8G8B8 || d.Format==D3DFMT_A8R8G8B8) &&
           t.x>=radius && t.y>=radius && t.x+radius<int(d.Width) && t.y+radius<int(d.Height) &&
           SUCCEEDED(dev->CreateRenderTarget(side,side,d.Format,D3DMULTISAMPLE_NONE,0,FALSE,&scaled,nullptr)) &&
           SUCCEEDED(dev->CreateOffscreenPlainSurface(side,side,d.Format,D3DPOOL_SYSTEMMEM,&ram,nullptr))) {
            RECT rect{t.x-radius,t.y-radius,t.x+radius,t.y+radius};
            D3DLOCKED_RECT bits{};
            if(SUCCEEDED(dev->StretchRect(src,&rect,scaled,nullptr,D3DTEXF_LINEAR)) &&
               SUCCEEDED(dev->GetRenderTargetData(scaled,ram)) &&
               SUCCEEDED(ram->LockRect(&bits,nullptr,D3DLOCK_READONLY))) {
                if(!t.file) {
                    wchar_t path[MAX_PATH];
                    if(swprintf_s(path,L"%s\\%08X.roi",directory,t.asset)>0) t.file=_wfsopen(path,L"wb",_SH_DENYWR);
                }
                if(t.file) {
                    LARGE_INTEGER qpc;QueryPerformanceCounter(&qpc);
                    fwrite(&qpc.QuadPart,8,1,t.file);
                    int meta[]={int(t.tick),t.x,t.y};fwrite(meta,sizeof(meta),1,t.file);
                    for(int y=0;y<side;++y) fwrite(static_cast<BYTE*>(bits.pBits)+bits.Pitch*y,side*4,1,t.file);
                    if(++t.count%12==0) fflush(t.file);
                }
                ram->UnlockRect();
            }
        }
        if(ram)ram->Release();if(scaled)scaled->Release();if(src)src->Release();
    }
}
}
