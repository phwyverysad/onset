#include "ombra/hotkeys.h"

#include "ombra/hotkey_spec.h"

#include "ombra/log.h"

#include <algorithm>

namespace ombra {

HotkeyManager* HotkeyManager::s_active_for_hook_ = nullptr;

HotkeyManager::~HotkeyManager() { UnregisterAll(); }

namespace {
std::atomic<HotkeyManager::KeyStateFn> g_key_state_for_test{nullptr};

bool KeyDown(int vk) {
    const HotkeyManager::KeyStateFn fn = g_key_state_for_test.load(std::memory_order_relaxed);
    return ((fn ? fn(vk) : GetAsyncKeyState(vk)) & 0x8000) != 0;
}

UINT CurrentModifierMask() {
    UINT mods = 0;
    if (KeyDown(VK_MENU))    mods |= MOD_ALT;
    if (KeyDown(VK_CONTROL)) mods |= MOD_CONTROL;
    if (KeyDown(VK_SHIFT))   mods |= MOD_SHIFT;
    if (KeyDown(VK_LWIN) || KeyDown(VK_RWIN)) mods |= MOD_WIN;
    return mods;
}
// A binding registered while its combo is still held (a rebind or resume lands within milliseconds
// of the key press that caused it) must not fire until the keys are released and pressed again.
// RegisterHotKey's MOD_NOREPEAT gives that for free; the poll and hook paths start latched.
bool HeldNow(const HotkeyBinding& b) {
    return KeyDown(static_cast<int>(b.vk)) && CurrentModifierMask() == b.mods;
}
}  // namespace

void HotkeyManager::SetKeyStateForTest(KeyStateFn fn) { g_key_state_for_test.store(fn); }

namespace {

std::string LegsText(bool ll, bool rhk, bool poll) {
    std::string s;
    const auto add = [&s](const char* leg) {
        if (!s.empty()) s += '+';
        s += leg;
    };
    if (ll) add("ll_hook");
    if (rhk) add("register_hotkey");
    if (poll) add("poll");
    return s.empty() ? "no backend" : s;
}

}  // namespace

HotkeyManager::RegisterResult HotkeyManager::RegisterPolled(int id, HotkeyBinding binding) {
    RegisterResult result;
    if (!EnsurePollingStarted()) {
        Log::Error("hotkey %s: could not start the polling thread", binding.name.c_str());
        return result;
    }
    Log::Info("hotkey %s -> GetAsyncKeyState polling", binding.name.c_str());
    RegisteredHotkey rh;
    rh.id            = id;
    rh.binding       = std::move(binding);
    rh.via_polling   = true;
    rh.poll_pressed  = HeldNow(rh.binding);
    rh.passed        = rh.poll_pressed;
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        bindings_.push_back(std::move(rh));
        ++poll_generation_;
    }
    poll_cv_.notify_all();
    result.ok          = true;
    result.via_polling = true;
    return result;
}

HotkeyManager::RegisterResult HotkeyManager::Register(int id, HotkeyBinding binding) {
    if (policy_ == HotkeyPolicy::kPolling) return RegisterPolled(id, std::move(binding));

    const std::string name = binding.name;
    RegisteredHotkey rh;
    rh.id      = id;
    rh.binding = binding;

    // Legs in parallel (the header comment): the hook consumes the trigger key, so while it
    // works the RegisterHotKey and poll legs stay silent; each covers a different way the hook
    // can miss (silently removed, elevated foreground, a game swallowing WM_HOTKEY delivery).
    if (policy_ == HotkeyPolicy::kAuto || policy_ == HotkeyPolicy::kLowLevelHook)
        rh.via_ll_hook = EnsureHookInstalled();

    DWORD rhk_err = 0;
    if (policy_ == HotkeyPolicy::kAuto || policy_ == HotkeyPolicy::kRegisterHotKey) {
        if (RegisterHotKey(target_, id, binding.mods | MOD_NOREPEAT, binding.vk)) {
            rh.via_register_hotkey = true;
        } else {
            rhk_err = GetLastError();
        }
    }

    if (policy_ == HotkeyPolicy::kAuto || policy_ == HotkeyPolicy::kLowLevelHook)
        rh.via_polling = EnsurePollingStarted();

    if (policy_ == HotkeyPolicy::kRegisterHotKey && !rh.via_register_hotkey) {
        // Explicit user choice: fail loudly, no fallback.
        Log::Error("hotkey %s: RegisterHotKey failed (err=%lu), backend=register_hotkey — no "
                   "fallback", name.c_str(), rhk_err);
        return {};
    }
    if (policy_ == HotkeyPolicy::kLowLevelHook && !rh.via_ll_hook)
        Log::Error("hotkey %s: could not install WH_KEYBOARD_LL (polling covers it)", name.c_str());

    RegisterResult result;
    result.via_ll_hook         = rh.via_ll_hook;
    result.via_register_hotkey = rh.via_register_hotkey;
    result.via_polling         = rh.via_polling;
    result.ok                  = rh.LegCount() > 0;
    if (!result.ok) {
        Log::Error("hotkey %s: no backend could be installed", name.c_str());
        return result;
    }

    // Latched like a fallback binding: a rebind landing while the combo is held must not fire
    // until it cycles — and because the foreground app already saw this key-down, `passed`
    // makes every leg pass the rest of this press through instead of partly consuming it.
    rh.passed       = HeldNow(rh.binding);
    rh.poll_pressed = rh.passed;
    rh.pairing.Expect(rh.LegMask());

    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        bindings_.push_back(std::move(rh));
        ++poll_generation_;
    }
    poll_cv_.notify_all();

    Log::Info("hotkey %s -> %s%s", name.c_str(),
              LegsText(result.via_ll_hook, result.via_register_hotkey, result.via_polling).c_str(),
              result.via_register_hotkey || policy_ != HotkeyPolicy::kAuto
                  ? ""
                  : " (RegisterHotKey unavailable; the other legs cover it)");
    if (policy_ == HotkeyPolicy::kAuto && !result.via_register_hotkey && rhk_err != 0)
        Log::Info("hotkey %s: RegisterHotKey failed (err=%lu) — another app likely holds this combo",
                  name.c_str(), rhk_err);
    return result;
}

bool HotkeyManager::EnsureHookInstalled() {
    if (ll_hook_) return true;
    pump_thread_       = GetCurrentThreadId();  // a hook-only manager still needs somewhere to post
    s_active_for_hook_ = this;
    ll_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &HotkeyManager::LowLevelKeyboardProc,
                                  GetModuleHandleW(nullptr), 0);
    if (!ll_hook_) {
        s_active_for_hook_ = nullptr;
        ll_installed_.store(false, std::memory_order_relaxed);
        return false;
    }
    ll_installed_.store(true, std::memory_order_relaxed);
    last_ll_tick_.store(GetTickCount64(), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        tracked_mods_ = CurrentModifierMask();  // seed the stream-tracked mask from async state
    }
    return true;
}

bool HotkeyManager::PostHotkey(int id, LPARAM tag) {
    return target_ ? PostMessageW(target_, WM_HOTKEY, static_cast<WPARAM>(id), tag)
                   : PostThreadMessageW(pump_thread_, WM_HOTKEY, static_cast<WPARAM>(id), tag);
}

void HotkeyManager::RequestHookReinstall() {
    const ULONGLONG now = GetTickCount64();
    ULONGLONG       last = last_reinstall_req_.load(std::memory_order_relaxed);
    if (now - last < 5000) return;  // at most one request per 5 s, however stale the tick stays
    if (!last_reinstall_req_.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;
    PostHotkey(0, kReinstallTag);  // id 0 matches no binding; DispatchWmHotkey routes it here
}

void HotkeyManager::ReinstallHook() {
    {  // pump thread only (called from DispatchWmHotkey)
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        bool any_ll = false;
        for (auto& rh : bindings_) {
            if (!rh.via_ll_hook) continue;
            any_ll = true;
            // The press in flight (if any) was partly ours: the foreground may or may not have
            // seen its key-down. Latch passed when the combo is still held so this press never
            // fires or is partly consumed after the reinstall.
            rh.consuming = false;
            rh.passed    = HeldNow(rh.binding);
        }
        if (!any_ll) return;
        tracked_mods_ = CurrentModifierMask();
        if (ll_hook_) {
            UnhookWindowsHookEx(ll_hook_);
            ll_hook_ = nullptr;
        }
        s_active_for_hook_ = this;
        ll_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &HotkeyManager::LowLevelKeyboardProc,
                                      GetModuleHandleW(nullptr), 0);
        if (!ll_hook_) s_active_for_hook_ = nullptr;
    }
    ll_installed_.store(ll_hook_ != nullptr, std::memory_order_relaxed);
    last_ll_tick_.store(GetTickCount64(), std::memory_order_relaxed);
    if (ll_hook_) {
        Log::Info("hotkey: WH_KEYBOARD_LL reinstalled (it had stopped reporting)");
    } else {
        Log::Warn("hotkey: WH_KEYBOARD_LL reinstall failed (err=%lu)", GetLastError());
    }
}

void HotkeyManager::SimulateHookLossForTest() {
    if (ll_hook_) {
        UnhookWindowsHookEx(ll_hook_);
        ll_hook_ = nullptr;
    }
    s_active_for_hook_ = nullptr;
    ll_installed_.store(false, std::memory_order_relaxed);
    last_ll_tick_.store(0, std::memory_order_relaxed);
}

void HotkeyManager::DispatchWmHotkey(WPARAM id, LPARAM lparam, DWORD time) {
    if (lparam == kReinstallTag) {  // the poll watchdog noticed the hook went silent
        ReinstallHook();
        return;
    }
    if (suspend_gate_.load(std::memory_order_relaxed)) return;  // Settings is recording a combo

    const HotkeySource source = lparam == kHookTag                        ? HotkeySource::LLHook
                                : (lparam == kPollTag || lparam == 0)     ? HotkeySource::Poll
                                                                          : HotkeySource::RegisterHotKey;
    std::function<void()> action;
    std::string  polled_name;  // set when a polled press fires (the log line below)
    std::wstring polled_game;
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        for (auto& rh : bindings_) {
            if (rh.id != static_cast<int>(id)) continue;
            if (rh.LegCount() > 1 && !rh.pairing.Report(source, time)) break;  // a leg echo
            if (source == HotkeySource::Poll && !foreground_game_.empty() &&
                undelivered_logged_.insert(foreground_game_).second) {
                polled_name = rh.binding.name;
                polled_game = foreground_game_;
            }
            action = rh.binding.action;
            break;
        }
    }
    // Once per game. Nearly always the game kept the other legs away; rarely the poll was a hair
    // first. Either way the press fired, which is what matters.
    if (!polled_name.empty())
        Log::Info("hotkey %s: fired by polling while %ls was focused", polled_name.c_str(), polled_game.c_str());
    if (!action) return;
    try {
        action();
    } catch (...) {
        // An action throwing on the pump thread would kill the process (and with it the hook);
        // the legs are redundant, so keep pumping.
        Log::Error("hotkey action threw; continuing");
    }
}

void HotkeyManager::SetForegroundGame(const std::wstring& name) {
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        if (foreground_game_ == name) return;
        foreground_game_ = name;
        ++poll_generation_;
    }
    poll_cv_.notify_all();
}

// static
LRESULT CALLBACK HotkeyManager::LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
    // Latch-and-return: this must stay fast enough that Windows never decides to silently unhook
    // it (LowLevelHooksTimeout) — see the header's discipline comment. All it does is read the vk
    // out of the OS-owned struct and hand off; OnLowLevelKeyEvent does the (still cheap) matching,
    // says whether a binding owns the key, and posts the press to the pump thread, so no action
    // ever runs inside the hook. A consumed event returns non-zero, which stops it here: the
    // foreground app never sees a key a bound combo has reserved (down, repeats and up alike).
    if (code == HC_ACTION && s_active_for_hook_) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        if (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) {
            if (s_active_for_hook_->OnLowLevelKeyEvent(kb->vkCode, /*down=*/true)) return 1;
        } else if (wparam == WM_KEYUP || wparam == WM_SYSKEYUP) {
            if (s_active_for_hook_->OnLowLevelKeyEvent(kb->vkCode, /*down=*/false)) return 1;
        }
    }
    // Everything no binding claims passes on untouched.
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool HotkeyManager::OnLowLevelKeyEvent(UINT vk, bool down) {
    // Cheap on purpose (see the header's hook-proc discipline): one atomic stamp, one lock, no
    // allocation, no async-state queries, no logging — the proc must return long before
    // LowLevelHooksTimeout or Windows silently unhooks it. A press is posted, not run.
    //
    // Returns true for the trigger key of a bound combo — the key-down that fires the action, the
    // auto-repeats of that same held press, and its key-up — so the foreground app never gets it.
    // A press the foreground app already saw (wrong modifiers at key-down, held when the binding
    // went live) passes whole: firing or partly consuming it later would stick the key there.
    last_ll_tick_.store(GetTickCount64(), std::memory_order_relaxed);

    int  fire[8];
    int  nfire    = 0;
    bool consumed = false;
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);

        if (IsModifierVk(vk)) {
            // Track modifiers from the stream itself (seeded from async state at install): the
            // mask at a trigger's key-down is then exactly what the user pressed, in order.
            UINT bit = 0;
            switch (vk) {
                case VK_MENU: case VK_LMENU: case VK_RMENU: bit = MOD_ALT; break;
                case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: bit = MOD_CONTROL; break;
                case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: bit = MOD_SHIFT; break;
                case VK_LWIN: case VK_RWIN: bit = MOD_WIN; break;
                default: break;
            }
            if (bit) {
                if (down) tracked_mods_ |= bit;
                else tracked_mods_ &= ~bit;
            }
            return false;  // modifiers themselves always pass (they precede any combo decision)
        }

        bool relevant = false;
        for (const auto& rh : bindings_) {
            if (rh.via_ll_hook && rh.binding.vk == vk) {
                relevant = true;
                break;
            }
        }
        if (!relevant || suspend_gate_.load(std::memory_order_relaxed)) return false;

        if (down) {
            bool any_passed = false;
            for (const auto& rh : bindings_) {
                if (!rh.via_ll_hook || rh.binding.vk != vk) continue;
                if (rh.consuming) consumed = true;
                if (rh.passed) any_passed = true;
            }
            if (consumed) return true;       // auto-repeat of a press we already took
            if (!any_passed) {
                // Exact modifier match, not subset — RegisterHotKey doesn't fire Alt+F10 for
                // Ctrl+Alt+F10 either, and the legs must agree.
                const UINT mods = tracked_mods_;
                for (auto& rh : bindings_) {
                    if (!rh.via_ll_hook || rh.binding.vk != vk || rh.binding.mods != mods) continue;
                    rh.consuming = true;
                    consumed     = true;
                    if (nfire < static_cast<int>(std::size(fire))) fire[nfire++] = rh.id;
                }
            }
            if (!consumed) {
                // The foreground app is about to see this key-down with no matching combo: mark
                // the press passed for every binding on this key, so adding the modifiers a
                // moment later (still held) can never fire it or swallow only its repeat/up.
                for (auto& rh : bindings_)
                    if (rh.via_ll_hook && rh.binding.vk == vk) rh.passed = true;
            }
        } else {
            for (auto& rh : bindings_) {
                if (!rh.via_ll_hook || rh.binding.vk != vk) continue;
                if (rh.consuming) {
                    rh.consuming = false;
                    consumed     = true;
                }
                rh.passed = false;
            }
        }
    }
    for (int i = 0; i < nfire; ++i) PostHotkey(fire[i], kHookTag);
    return consumed;
}

bool HotkeyManager::EnsurePollingStarted() {
    if (poll_thread_.joinable()) return true;
    pump_thread_ = GetCurrentThreadId();
    poll_stop_.store(false, std::memory_order_relaxed);
    poll_thread_ = std::thread(&HotkeyManager::PollLoop, this);
    return true;
}

void HotkeyManager::PollLoop() {
    Log::SetThreadName("hotkeys");
    // Same shape as OBS's own hotkey thread (libobs/obs-hotkey.c polls at 40Hz). Sleep(15) measured
    // ~46 Hz at the default timer resolution (2026-11-03). Two jobs: fire presses no other leg
    // saw (a game swallowing WM_HOTKEY delivery, an elevated foreground blinding the LL hook),
    // and watch the LL hook's heartbeat — if keyboard activity happens while its last-callback
    // tick is stale, the hook is dead and the pump thread is asked to reinstall it. Edge rules
    // mirror the hook's: a press fires once at the combo's key-down, unlatches only on the
    // trigger's release, and a press first seen with the wrong modifiers is passed for good.
    // A press is posted, not run: the action belongs on the pump thread (header comment).
    // With no poll-leg bindings it sleeps on poll_cv_: no wake-ups at all.
    constexpr DWORD kPollIntervalMs = 15;
    std::vector<int> fire;
    std::unique_lock<std::mutex> lock(bindings_mutex_);
    while (!poll_stop_.load(std::memory_order_relaxed)) {
        const bool any_polled = std::any_of(bindings_.begin(), bindings_.end(),
                                            [](const RegisteredHotkey& rh) { return rh.via_polling; });
        if (!any_polled) {
            const uint64_t generation = poll_generation_;
            poll_cv_.wait(lock, [&] {
                return poll_stop_.load(std::memory_order_relaxed) || poll_generation_ != generation;
            });
            continue;
        }

        fire.clear();
        bool poll_fired    = false;
        bool saw_activity  = false;
        const UINT mods    = CurrentModifierMask();
        const bool gated   = suspend_gate_.load(std::memory_order_relaxed);
        if (mods != 0) saw_activity = true;
        for (auto& rh : bindings_) {
            if (!rh.via_polling) continue;
            const bool down = KeyDown(static_cast<int>(rh.binding.vk));
            if (down) saw_activity = true;
            if (!down) {
                rh.poll_pressed = false;
                rh.passed       = false;
                continue;
            }
            if (rh.binding.mods != mods) {
                if (!rh.poll_pressed) rh.passed = true;  // foreground saw it: never fire later
                continue;
            }
            if (!rh.poll_pressed) {
                rh.poll_pressed = true;
                if (!gated && !rh.passed) {
                    fire.push_back(rh.id);
                    poll_fired = true;
                }
            }
        }
        lock.unlock();
        for (const int id : fire) PostHotkey(id, kPollTag);

        // Watchdog: activity a poll pass can see but the LL callback stream has been silent
        // through means the hook is gone (or never sees this foreground). Ask once per episode;
        // the 5 s throttle in RequestHookReinstall bounds repeats. While the hook works it
        // swallows the trigger before async state updates, so this stays quiet by construction.
        if (ll_installed_.load(std::memory_order_relaxed) && (poll_fired || saw_activity)) {
            const ULONGLONG now  = GetTickCount64();
            const ULONGLONG last = last_ll_tick_.load(std::memory_order_relaxed);
            if (last == 0 || now - last > 2000) RequestHookReinstall();
        }
        Sleep(kPollIntervalMs);
        lock.lock();
    }
}

void HotkeyManager::ClearBindings() {
    {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        for (const auto& rh : bindings_)
            if (rh.via_register_hotkey) UnregisterHotKey(target_, rh.id);
        bindings_.clear();
        ++poll_generation_;
    }
    poll_cv_.notify_all();
}

void HotkeyManager::UnregisterAll() {
    ClearBindings();
    if (ll_hook_) {
        UnhookWindowsHookEx(ll_hook_);
        ll_hook_ = nullptr;
    }
    ll_installed_.store(false, std::memory_order_relaxed);
    if (s_active_for_hook_ == this) s_active_for_hook_ = nullptr;
    if (poll_thread_.joinable()) {
        {
            // Under the mutex: stored between the poll thread's predicate check and its wait,
            // the notify would be lost.
            std::lock_guard<std::mutex> lock(bindings_mutex_);
            poll_stop_.store(true, std::memory_order_relaxed);
        }
        poll_cv_.notify_all();
        poll_thread_.join();
    }
}

HotkeyPolicy ParseHotkeyPolicy(const std::string& name, bool* known) {
    if (known) *known = true;
    if (name == "register_hotkey") return HotkeyPolicy::kRegisterHotKey;
    if (name == "ll_hook")         return HotkeyPolicy::kLowLevelHook;
    if (name == "poll")            return HotkeyPolicy::kPolling;
    if (name == "auto")            return HotkeyPolicy::kAuto;
    if (known) *known = false;
    return HotkeyPolicy::kAuto;
}

const char* HotkeyPolicyName(HotkeyPolicy policy) {
    switch (policy) {
        case HotkeyPolicy::kAuto:           return "auto";
        case HotkeyPolicy::kRegisterHotKey: return "register_hotkey";
        case HotkeyPolicy::kLowLevelHook:   return "ll_hook";
        case HotkeyPolicy::kPolling:        return "poll";
    }
    return "auto";
}

// --- HotkeyRegistry ------------------------------------------------------------------------------

HotkeyRegistry::HotkeyRegistry(std::vector<HotkeyActionSpec> actions, HotkeyPolicy initial_policy)
    : actions_(std::move(actions)), manager_(initial_policy) {
    wanted_.policy = initial_policy;
    for (const auto& a : actions_) wanted_.specs[a.key] = a.default_spec;
}

HotkeyRegistry::~HotkeyRegistry() { Shutdown(); }

void HotkeyRegistry::Notify() {
    if (HWND hwnd = hwnd_.load()) PostMessageW(hwnd, kNotifyMessage, 0, 0);
}

void HotkeyRegistry::RequestBindings(HotkeyPolicy policy, const std::map<std::string, std::string>& specs) {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        wanted_.policy = policy;
        for (const auto& [key, spec] : specs) {
            if (wanted_.specs.count(key)) wanted_.specs[key] = spec;
        }
    }
    Notify();
}

void HotkeyRegistry::RequestSuspend(bool suspend) {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        suspend_until_ = suspend ? GetTickCount64() + suspend_lease_ms_ : 0;
    }
    // Immediate, before the pump applies anything: the candidate combo must reach the capture
    // control (and must not fire the old action) from the very next keystroke.
    manager_.SetSuspendGate(suspend);
    Notify();
}

HotkeyStatus HotkeyRegistry::Status() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

void HotkeyRegistry::ApplyPending() {
    Wanted wanted;
    bool   suspended = false;
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        wanted    = wanted_;
        suspended = suspend_until_ != 0 && GetTickCount64() < suspend_until_;
        if (!suspended) suspend_until_ = 0;
    }
    HWND hwnd = hwnd_.load();
    if (hwnd) {
        // While suspended, a 1 s timer re-checks the lease; nothing else would wake the pump.
        if (suspended) SetTimer(hwnd, kLeaseTimerId, 1000, nullptr);
        else KillTimer(hwnd, kLeaseTimerId);
    }
    if (applied_once_ && wanted == applied_ && suspended == applied_suspended_) return;

    manager_.SetSuspendGate(suspended);
    // A full re-register even when one spec changed: clearing every binding first means a swap
    // (save <-> screenshot) never collides with itself halfway through. The hook and the poll
    // thread stay alive across the swap, so there is no dead gap where keys leak through.
    manager_.ClearBindings();
    manager_.SetPolicy(wanted.policy);
    HotkeyStatus status;
    status.policy    = HotkeyPolicyName(wanted.policy);
    status.suspended = suspended;
    if (suspended) {
        Log::Info("hotkeys: suspended while Settings records a new combo");
    } else {
        for (const auto& a : actions_) {
            const std::string& configured = wanted.specs[a.key];
            if (configured.empty()) continue;  // no shortcut: nothing to bind or report
            HotkeyCombo combo;
            std::string spec = configured;
            if (!ParseHotkeySpec(configured, combo)) {
                if (a.default_spec.empty()) {
                    Log::Warn("config %s: could not parse \"%s\" — left without a shortcut", a.key.c_str(), configured.c_str());
                    continue;
                }
                Log::Warn("config %s: could not parse \"%s\" — falling back to %s", a.key.c_str(),
                          configured.c_str(), a.default_spec.c_str());
                spec = a.default_spec;
                ParseHotkeySpec(spec, combo);
            }
            const auto reg = manager_.Register(a.id, HotkeyBinding{a.key, combo.mods, combo.vk, a.action});
            HotkeyBindingStatus bs;
            bs.key  = a.key;
            bs.spec = FormatHotkeySpec(combo);
            bs.ok   = reg.ok;
            if (reg.ok) {
                bs.backend = LegsText(reg.via_ll_hook, reg.via_register_hotkey, reg.via_polling);
            } else {
                Log::Error("hotkey %s (%s) is not registered under any backend", a.key.c_str(), spec.c_str());
            }
            status.bindings.push_back(std::move(bs));
        }
        if (applied_suspended_) Log::Info("hotkeys: resumed");
    }
    applied_once_      = true;
    applied_           = std::move(wanted);
    applied_suspended_ = suspended;
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = std::move(status);
}

bool HotkeyRegistry::HandleWindowMessage(HWND, UINT msg, WPARAM wparam, LPARAM lparam) {
    // Only a modal loop gets here (the tray menu): the engine's pump dispatches WM_HOTKEY itself.
    if (msg == WM_HOTKEY) {
        DispatchWmHotkey(wparam, lparam, static_cast<DWORD>(GetMessageTime()));
        return true;
    }
    if (msg == kNotifyMessage || (msg == WM_TIMER && wparam == kLeaseTimerId)) {
        ApplyPending();
        return true;
    }
    return false;
}

void HotkeyRegistry::Shutdown() {
    manager_.UnregisterAll();
    if (HWND hwnd = hwnd_.load()) KillTimer(hwnd, kLeaseTimerId);
}

}  // namespace ombra
