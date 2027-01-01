#include <atomic>
#include <deque>
#include <mutex>

#include "xam/achievements.h"
#include "xam/xam.h"

namespace xam {

using namespace kernel;

namespace {

constexpr uint32_t kAreaSystem = 0x1;
constexpr uint32_t kAreaLive = 0x2;

struct Note {
    uint32_t id;
    uint32_t param;
    bool held;  // hidden until a poll finds nothing else
};

// a listener is a waitable event, set while notifications wait in its queue
struct Listener : Object {
    uint64_t mask = 0;
    std::deque<Note> queue;
    Listener() : Object(ObjType::Event) { notification = true; }
};

std::mutex g_lock;
std::vector<std::weak_ptr<Listener>> g_listeners;
std::atomic<uint32_t> g_popup_position{kPopupBottom};

// an id's area is its top bits
uint64_t AreaOf(uint32_t id) { return 1ull << (id >> 25); }

bool Push(Listener& l, uint32_t id, uint32_t param, bool held = false) {
    if (!(l.mask & AreaOf(id))) return false;
    l.queue.push_back({id, param, held});
    SetEvent(l);
    return true;
}

bool PushAll(uint32_t id, uint32_t param, bool held) {
    std::lock_guard<std::mutex> lock(g_lock);
    bool pushed = false;
    for (auto& w : g_listeners)
        if (auto l = w.lock()) pushed |= Push(*l, id, param, held);
    return pushed;
}

}  // namespace

bool Notify(uint32_t id, uint32_t param) { return PushAll(id, param, false); }

uint32_t PopupPosition() { return g_popup_position; }

void UiOpened() { PushAll(kNotifyUi, 1, false); }

void UiClosed() { PushAll(kNotifyUi, 0, false); }

// titles drain their queue each frame and wait to see the UI open, so the close comes a poll later
void ShowUi() {
    PushAll(kNotifyUi, 1, false);
    PushAll(kNotifyUi, 0, true);
}

}  // namespace xam

namespace kernel {

using namespace xam;

// (area mask, version): a new listener hears who is signed in, and on Live
XAM_EXPORT(0x28A, XamNotifyCreateListener) {
    auto l = std::make_shared<Listener>();
    l->mask = a[0];
    std::lock_guard<std::mutex> lock(g_lock);
    g_listeners.push_back(l);
    if ((l->mask & kAreaSystem) && SignedIn(0)) Push(*l, kNotifySigninChanged, kUserZero);
    if ((l->mask & kAreaLive) && OnLive()) Push(*l, kNotifyLiveConnectionChanged, kLiveConnected);
    return NewHandle(l);
}

// (listener, id wanted or 0, id out, param out): true when one was taken
XAM_EXPORT(0x28B, XNotifyGetNext) {
    auto l = std::dynamic_pointer_cast<Listener>(FromHandle(a[0]));
    if (!l) return 0;
    FinishSwitch();
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = l->queue.begin();
    while (it != l->queue.end() && (it->held || (a[1] && it->id != a[1]))) ++it;
    if (it == l->queue.end()) {
        for (Note& n : l->queue) n.held = false;
        return 0;
    }
    W32(a[2], it->id);
    W32(a[3], it->param);
    if (it->id == kNotifySigninChanged) HeardSignIn();
    l->queue.erase(it);
    if (l->queue.empty()) ResetEvent(*l);
    return 1;
}

// (position): PopupSide bits
XAM_EXPORT(0x28C, XNotifyPositionUI) {
    g_popup_position = a[0];
    return 0;
}

}  // namespace kernel
