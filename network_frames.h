#pragma once
#include <algorithm>
#include <atomic>

// The update thread owns the scene history. Only the fields used by Present
// cross to the render thread. All times except the native interval are QPC ticks.
struct NetworkFrames {
    using Tick = long long;
    enum Pass { idle, regular, fresh, resumed, extra };
    std::atomic<Pass> pass{idle};
    std::atomic<Tick> deadline{0}, swapCost{0};
    std::atomic<unsigned> extraPresents{0};
    std::atomic<bool> lastWasExtra{false};
    void* session{};
    void* world{};
    unsigned logic{}, seenExtras{};
    Tick ordinaryAt{}, advancedAt{}, interval{}, sceneCost{}, retryAfter{}, heldAt{};
    bool latest{};

    void bind(void* newSession, void* newWorld) {
        if (newSession==session && newWorld==world) return;
        session=newSession; world=newWorld;
        ordinaryAt=advancedAt=interval=sceneCost=retryAfter=heldAt=0;
        latest=false;
        pass.store(idle); deadline.store(0); swapCost.store(0);
        lastWasExtra.store(false); seenExtras=extraPresents.load();
    }
    bool connected() const {return session && world;}
    bool canRedrawHeld(unsigned frame, Tick at, Tick hz) const {
        const Tick step=std::max(hz/30,interval);
        return ordinaryAt && frame==logic && at-ordinaryAt>step+step/2 && at-heldAt>=hz/30;
    }

    void beginOrdinary(unsigned frame, Tick at, Tick hz) {
        const auto count=extraPresents.load();
        const auto step=std::max(hz/30,interval);
        const bool reset=!ordinaryAt || frame<logic;
        const bool changed=reset || frame!=logic;
        const bool late=!reset && (at-ordinaryAt>step+step/2 || at-advancedAt>2*step+step/2);
        latest=reset || late || count==seenExtras;
        if (changed) advancedAt=at;
        logic=frame; ordinaryAt=at; seenExtras=count;
        pass.store(changed ? (late ? resumed : fresh) : regular);
    }
    void endOrdinary(Tick cost) {
        pass.store(idle);
        sceneCost=std::max(cost,sceneCost-sceneCost/8);
    }
    bool beginExtra(Tick at, Tick hz, unsigned intervalMs, unsigned elapsedMs,
                    Tick due, Tick period) {
        interval=Tick(intervalMs)*hz/1000;
        if (elapsedMs>=intervalMs || at<retryAfter) return false;
        const Tick end=at+Tick(intervalMs-elapsedMs)*hz/1000;
        const Tick margin=std::max<Tick>(1,hz/1000);
        const Tick presentAt=std::max(at,due);
        // Budget a whole additional scene, including its swap. Reserve a slot
        // for the native scene near the end of a capped interval.
        if (end-at<=std::max(2*margin,sceneCost+sceneCost/2+margin) ||
            end-presentAt<=std::max(period/2,swapCost.load()+margin)) return false;
        deadline.store(end);
        pass.store(extra);
        return true;
    }
    void endExtra(Tick at, Tick finished) {
        pass.store(idle);
        sceneCost=std::max(sceneCost,finished-at);
        if (finished>=deadline.load()) retryAfter=finished+interval;
    }
    bool canSwap(Pass kind, Tick at, Tick due, Tick hz) const {
        return kind!=extra || deadline.load()-std::max(at,due)>swapCost.load()+std::max<Tick>(1,hz/1000);
    }
    bool hasPriority(Pass kind, Tick at, Tick due, Tick period) const {
        return kind==resumed || ((kind==fresh || (kind==regular && due-at<=period/2)) && lastWasExtra.load());
    }
    Tick nextSlot(Pass kind, Tick at, Tick due, Tick period) const {
        // Keep the cap on its time grid through normal timer jitter. An early
        // native submission pays back its slot, and a long gap starts a new grid.
        if (kind!=idle && due && at-due<=period/4) return due+period;
        return at+period;
    }
    void presented(Pass kind, Tick cost) {
        if (kind==idle) return;
        lastWasExtra.store(kind==extra);
        if (kind==extra) extraPresents.fetch_add(1);
        if (kind==resumed) pass.compare_exchange_strong(kind,regular);
        const Tick previous=swapCost.load();
        swapCost.store(std::max(cost,previous-previous/8));
    }
};
