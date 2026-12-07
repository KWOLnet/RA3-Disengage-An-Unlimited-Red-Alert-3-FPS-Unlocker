namespace {
struct CursorPose {
    Transform matrix;
    float width, height;
    DWORD color;
};
struct CursorPart {
    void* decal{};
    Transform* matrix{};
    CursorPose from{}, to{};
};
struct RadiusSamples {
    std::mutex lock;
    std::atomic<bool> visible{false};
    std::vector<CursorPart> parts;
    void* instance{};
    void* definition{};
    unsigned frame{};
    LONGLONG stamp{}, interval{};
} radius;

DWORD blendCursorColor(DWORD from,DWORD to,float alpha) {
    DWORD color=0;
    for (unsigned shift=0;shift<32;shift+=8) {
        const int a=(from>>shift)&255, b=(to>>shift)&255;
        color|=static_cast<DWORD>(a+(b-a)*alpha+0.5f)<<shift;
    }
    return color;
}

void recordRadius(void* owner) {
    void* cursor=field<void*>(owner,36);
    auto client=game<void*>(0x00CDB750);
    if (!active || !cursor || !client || !field<BYTE>(client,313) ||
        field<uintptr_t>(cursor,0)!=0x00BED3C0) {
        if (radius.visible.exchange(false)) {
            std::lock_guard<std::mutex> guard(radius.lock);
            radius.parts.clear();
            radius.instance=nullptr;
        }
        return;
    }
    using ClientFrame=unsigned (__thiscall*)(void*);
    const auto frame=reinterpret_cast<ClientFrame>(field<void**>(client,0)[0x74/4])(client);
    const auto stamp=now();
    const auto first=field<BYTE*>(cursor,40), end=field<BYTE*>(cursor,44);
    const size_t count=first ? (end-first)/52 : 0;
    void* definition=field<void*>(cursor,16);
    std::lock_guard<std::mutex> guard(radius.lock);
    const bool same=cursor==radius.instance && definition==radius.definition;
    const bool repeat=same && frame==radius.frame;
    const auto elapsed=stamp-radius.stamp;
    const bool continuous=same && frame-radius.frame==1 && elapsed>0 && elapsed<=frequency/8;
    radius.parts.resize(count);
    for (size_t i=0;i<count;++i) {
        auto component=first+i*52;
        auto decal=field<void*>(component,0);
        auto matrix=reinterpret_cast<Transform*>(component+4);
        auto& part=radius.parts[i];
        if (!decal || field<Transform*>(decal,88)!=matrix) {part={}; continue;}
        const CursorPose sample{*matrix,field<float>(decal,92),field<float>(decal,96),field<DWORD>(decal,40)};
        const bool matches=same && part.decal==decal && part.matrix==matrix;
        if (!repeat || !matches) part.from=continuous && matches ? part.to : sample;
        // A camera cut or a teleport should appear immediately on screen.
        const float dx=sample.matrix.m[3]-part.from.matrix.m[3],dy=sample.matrix.m[7]-part.from.matrix.m[7];
        if (dx*dx+dy*dy>700.0f*700.0f) part.from=sample;
        part.to=sample;part.decal=decal;part.matrix=matrix;
    }
    if (!repeat) {
        radius.stamp=stamp;
        radius.interval=continuous ? elapsed : 0;
    }
    radius.instance=cursor;radius.definition=definition;radius.frame=frame;
    radius.visible.store(count!=0);
}
}

extern "C" int __fastcall UpdateTargetCursor(void* owner) {
    // The native UI owns visibility, target picking and the once-per-client-frame update.
    const auto result=reinterpret_cast<int (__thiscall*)(void*)>(0x00A84960)(owner);
    recordRadius(owner);
    return result;
}

extern "C" char __fastcall DrawTargetDecal(void* manager,void*,void* decal,int pass) {
    using Draw=char (__thiscall*)(void*,void*,int);
    const auto draw=reinterpret_cast<Draw>(0x0091FE10);
    if (!renderingScene.load() || !radius.visible.load()) return draw(manager,decal,pass);
    auto& matrix=field<Transform*>(decal,88);
    CursorPart sample;
    float alpha=1.0f;
    {
        std::lock_guard<std::mutex> guard(radius.lock);
        for (const auto& part:radius.parts) {
            if (part.decal!=decal || part.matrix!=matrix || !radius.interval) continue;
            sample=part;
            const auto at=std::max(now(),extraPresentTarget.load());
            alpha=static_cast<float>(std::clamp(double(at-radius.stamp)/radius.interval,0.0,1.0));
            break;
        }
    }
    if (alpha>=1.0f) return draw(manager,decal,pass);
    auto& width=field<float>(decal,92);
    auto& height=field<float>(decal,96);
    auto& color=field<DWORD>(decal,40);
    const auto savedColor=color;
    const auto savedWidth=width,savedHeight=height;
    Transform shown;
    blendTransform(&sample.from.matrix,&sample.to.matrix,alpha,&shown);
    matrix=&shown;
    if (color==sample.to.color) color=blendCursorColor(sample.from.color,sample.to.color,alpha);
    width=sample.from.width+(sample.to.width-sample.from.width)*alpha;
    height=sample.from.height+(sample.to.height-sample.from.height)*alpha;
    const auto result=draw(manager,decal,pass);
    matrix=sample.matrix;width=savedWidth;height=savedHeight;color=savedColor;
    return result;
}
