// Hotkey specs (hotkey_spec.h), set_config's hotkey validation (config.cpp) and the engine's live
// rebind/suspend path (HotkeyRegistry, hotkeys.h). Headless, no GPU.
//
// Registry tests run under the polling policy with Ctrl+Alt+Shift+F2x combos: polling claims nothing
// system-wide (no RegisterHotKey, no hook), and nobody presses those while the suite runs.

#include <doctest/doctest.h>

#include "ombra/config.h"
#include "ombra/hotkey_spec.h"
#include "ombra/hotkeys.h"
#include "ombra/json.h"

#include <windows.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

TEST_CASE("hotkey spec: parse is case-insensitive and order-free; format is canonical") {
    HotkeyCombo a, b;
    REQUIRE(ParseHotkeySpec("alt+f10", a));
    REQUIRE(ParseHotkeySpec("Alt+F10", b));
    CHECK(a == b);
    CHECK(a.mods == MOD_ALT);
    CHECK(a.vk == VK_F10);

    HotkeyCombo c;
    REQUIRE(ParseHotkeySpec("shift+win+ctrl+alt+pageup", c));
    CHECK(FormatHotkeySpec(c) == "Ctrl+Alt+Shift+Win+PageUp");

    HotkeyCombo n;
    REQUIRE(ParseHotkeySpec("Ctrl+Num7", n));
    CHECK(n.vk == VK_NUMPAD7);
    CHECK(FormatHotkeySpec(n) == "Ctrl+Num7");
}

TEST_CASE("hotkey spec: rejects what it can't bind") {
    HotkeyCombo c;
    CHECK_FALSE(ParseHotkeySpec("", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+Alt+X", c));
    CHECK_FALSE(ParseHotkeySpec("Hyper+X", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+F25", c));
    CHECK_FALSE(ParseHotkeySpec("Alt+`", c));  // layout-dependent, deliberately unsupported
    CHECK(FormatHotkeySpec(HotkeyCombo{MOD_ALT, VK_OEM_3}).empty());
}

TEST_CASE("hotkey spec: a global hotkey needs Ctrl, Alt or Win") {
    CHECK(ValidateHotkeySpec("Alt+F10") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Win+F9") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("A") == HotkeyProblem::NeedsModifier);
    CHECK(ValidateHotkeySpec("F12") == HotkeyProblem::NeedsModifier);
    // Shift alone would eat every capital letter under RegisterHotKey.
    CHECK(ValidateHotkeySpec("Shift+A") == HotkeyProblem::NeedsModifier);
    // Macro keys nobody types may stand alone.
    CHECK(ValidateHotkeySpec("F13") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Shift+F24") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("Alt+F4") == HotkeyProblem::Reserved);
    CHECK(ValidateHotkeySpec("Ctrl+Alt+F4") == HotkeyProblem::None);
    CHECK(ValidateHotkeySpec("nonsense") == HotkeyProblem::Unparseable);
}

namespace {

JsonValue Patch(const char* key, const char* value) {
    JsonValue o = JsonValue::MakeObject();
    o.Set(key, JsonValue::MakeStr(value));
    return o;
}

bool Rejected(const ConfigPatchResult& r, const std::string& key) {
    for (const auto& issue : r.rejected) {
        if (issue.key == key) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("config: a hotkey patch is canonicalised, and a bad or duplicate one is refused") {
    Config cfg;
    REQUIRE(cfg.hotkeys_save_replay == "Alt+F10");

    // Record's default is Alt+F9: an invalid Record goes back to it, so Save can't keep it too.
    {
        Config clash;
        const std::string record = clash.hotkeys_toggle_record, save = clash.hotkeys_save_replay;
        REQUIRE(record == "Alt+F9");
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("hotkeys.save_replay", JsonValue::MakeStr(record));
        patch.Set("hotkeys.toggle_record", JsonValue::MakeStr("invalid"));
        ApplyConfigPatch(clash, patch);
        CHECK(clash.hotkeys_toggle_record == record);
        CHECK(clash.hotkeys_save_replay == save);
    }

    auto r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "ctrl+shift+s"));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "S"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // Same combo as the screenshot hotkey, spelled differently.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "alt+f1"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // A swap in one patch is fine: the result has no duplicate.
    JsonValue swap = JsonValue::MakeObject();
    swap.Set("hotkeys.screenshot", JsonValue::MakeStr("Alt+F9"));
    swap.Set("hotkeys.toggle_record", JsonValue::MakeStr("Alt+F1"));
    r = ApplyConfigPatch(cfg, swap);
    CHECK(r.rejected.empty());
    CHECK(cfg.hotkeys_screenshot == "Alt+F9");
    CHECK(cfg.hotkeys_toggle_record == "Alt+F1");

    // The buffer toggle has no shortcut by default; one can be set and taken away again.
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", "alt+f8"));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer == "Alt+F8");
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "Alt+F8"));
    CHECK(Rejected(r, "hotkeys.save_replay"));  // the toggle has it now
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    // Record has one by default and can still have none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_record", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_record"));
    CHECK(cfg.hotkeys_toggle_record.empty());
    // One with a default too, and none clashes with none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.overlay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.overlay"));
    CHECK(cfg.hotkeys_overlay.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay.empty());
}

TEST_CASE("migration: a config from before Record's default keeps its keys; a current one is untouched") {
    // Written in full by an older version: the toggle on Alt+F9, no Record key at all.
    JsonValue old_root = ParseJson(R"({"hotkeys": {"save_replay": "Alt+F10", "toggle_buffer": "Alt+F9"}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(old_cfg.hotkeys_toggle_record.empty());

    // A partial file (hand-edited) from then had the toggle on its default, Alt+F9: it keeps that.
    JsonValue sparse_root = ParseJson(R"({"buffer": {"seconds": 60}})");
    CHECK(MigrateLegacyConfig(sparse_root));
    Config sparse_cfg;
    CHECK(ApplyConfigPatch(sparse_cfg, sparse_root).rejected.empty());
    CHECK(sparse_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(sparse_cfg.hotkeys_toggle_record.empty());

    // A file that has the Record key (written since it existed), even empty, stays as it is.
    JsonValue cur_root = ParseJson(R"({"config_version": 2, "hotkeys": {"toggle_buffer": "Alt+F9", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(cur_root));
    Config cur_cfg;
    CHECK(ApplyConfigPatch(cur_cfg, cur_root).rejected.empty());
    CHECK(cur_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(cur_cfg.hotkeys_toggle_record.empty());

    // A new install writes the new defaults: Record on Alt+F9, the toggle unbound.
    const Config fresh;
    CHECK(fresh.hotkeys_toggle_record == "Alt+F9");
    CHECK(fresh.hotkeys_toggle_buffer.empty());
}

TEST_CASE("migration: the old poll default becomes auto once; a later choice of poll stays") {
    JsonValue old_root = ParseJson(R"({"hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());  // config_version is no unknown key
    CHECK(old_cfg.hotkeys_backend == "auto");

    // A migrated (or new) file, with the user picking poll afterwards: left alone.
    JsonValue chosen_root =
        ParseJson(R"({"config_version": 2, "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.hotkeys_backend == "poll");

    // A hand-broken version counts as current: repaired, the user's poll kept.
    JsonValue broken_root =
        ParseJson(R"({"config_version": "1", "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(broken_root));
    Config broken_cfg;
    CHECK(ApplyConfigPatch(broken_cfg, broken_root).rejected.empty());
    CHECK(broken_cfg.hotkeys_backend == "poll");

    // An old file on another method keeps it.
    JsonValue ll_root = ParseJson(R"({"hotkeys": {"backend": "ll_hook", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(ll_root));
    Config ll_cfg;
    CHECK(ApplyConfigPatch(ll_cfg, ll_root).rejected.empty());
    CHECK(ll_cfg.hotkeys_backend == "ll_hook");
}

TEST_CASE("migration: the old p4 default becomes auto once; a later choice of p4 stays") {
    JsonValue old_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.encode_preset == "auto");

    JsonValue chosen_root = ParseJson(R"({"config_version": 2, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.encode_preset == "p4");

    JsonValue other_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p2"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(other_root));
    Config other_cfg;
    CHECK(ApplyConfigPatch(other_cfg, other_root).rejected.empty());
    CHECK(other_cfg.encode_preset == "p2");

    CHECK(Config{}.encode_preset == "auto");
}

TEST_CASE("hotkey registry: an action with no shortcut is neither bound nor reported") {
    HotkeyRegistry reg({{1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
                        {5, "hotkeys.toggle_record", "", [] {}}},
                       HotkeyPolicy::kPolling);
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].key == "hotkeys.save_replay");

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 2);
    CHECK(reg.Status().bindings[1].spec == "Ctrl+Alt+Shift+F19");
    CHECK(reg.Status().bindings[1].ok);

    // Unparseable, with no default to fall back on: no shortcut, not a guess.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "garbage"}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);

    // Empty for an action with a default: none either. Unparseable: its default.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.empty());
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "garbage"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].spec == "Ctrl+Alt+Shift+F20");
}

namespace {

std::vector<HotkeyActionSpec> NoopActions() {
    return {
        {1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
        {2, "hotkeys.screenshot", "Ctrl+Alt+Shift+F21", [] {}},
        {3, "hotkeys.toggle_buffer", "Ctrl+Alt+Shift+F22", [] {}},
        {4, "hotkeys.overlay", "Ctrl+Alt+Shift+F23", [] {}},
    };
}

const HotkeyBindingStatus* Find(const HotkeyStatus& s, const std::string& key) {
    for (const auto& b : s.bindings) {
        if (b.key == key) return &b;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("hotkey registry: live rebind, suspend and resume under polling") {
    HotkeyRegistry reg(NoopActions(), HotkeyPolicy::kPolling);
    reg.ApplyPending();
    HotkeyStatus s = reg.Status();
    CHECK(s.policy == "poll");
    CHECK_FALSE(s.suspended);
    REQUIRE(s.bindings.size() == 4);
    for (const auto& b : s.bindings) {
        CHECK(b.ok);
        CHECK(b.backend == "poll");
    }

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    s = reg.Status();
    REQUIRE(Find(s, "hotkeys.save_replay"));
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
    CHECK(Find(s, "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");

    // Unparseable falls back to that action's default instead of leaving it unbound.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.overlay", "garbage"}});
    reg.ApplyPending();
    CHECK(Find(reg.Status(), "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");
    CHECK(Find(reg.Status(), "hotkeys.overlay")->ok);

    reg.RequestSuspend(true);
    reg.ApplyPending();
    s = reg.Status();
    CHECK(s.suspended);
    CHECK(s.bindings.empty());

    // A rebind while suspended waits for the resume.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.screenshot", "Ctrl+Alt+Shift+F18"}});
    reg.ApplyPending();
    CHECK(reg.Status().suspended);

    reg.RequestSuspend(false);
    reg.ApplyPending();
    s = reg.Status();
    CHECK_FALSE(s.suspended);
    REQUIRE(s.bindings.size() == 4);
    CHECK(Find(s, "hotkeys.screenshot")->spec == "Ctrl+Alt+Shift+F18");
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
}

namespace {

// A real TrackPopupMenu on a separate desktop, so nothing shows or takes focus.
// WM_HOTKEY is posted rather than pressed: posting to the window is what RegisterHotKey(hwnd) does.
struct MenuRun {
    HotkeyRegistry* reg = nullptr;
    bool in_menu = false, entered = false;
    int  window_hotkeys_in_menu = 0, thread_hotkeys = 0;
    DWORD tid = 0;
};
MenuRun* g_menu_run = nullptr;

LRESULT CALLBACK MenuTestWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    MenuRun* run = g_menu_run;
    if (msg == WM_ENTERMENULOOP) {
        run->in_menu = run->entered = true;
        PostMessageW(hwnd, WM_HOTKEY, 1, 0);          // what the engine does now
        PostThreadMessageW(run->tid, WM_HOTKEY, 2, 0);  // what it did: the menu's loop drops this
        SetTimer(hwnd, 7, 100, nullptr);
        return 0;
    }
    if (msg == WM_TIMER && wparam == 7) {
        KillTimer(hwnd, 7);
        EndMenu();
        return 0;
    }
    if (msg == WM_EXITMENULOOP) run->in_menu = false;
    if (run && run->reg && run->reg->HandleWindowMessage(hwnd, msg, wparam, lparam)) return 0;
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void RunMenuOnOwnDesktop(MenuRun* run, bool* registered) {
    run->tid = GetCurrentThreadId();
    HDESK original = GetThreadDesktop(run->tid);
    HDESK desk =CreateDesktopW(L"ombra-tests-menu", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desk || !SetThreadDesktop(desk)) return;
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc   = MenuTestWndProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"OnsetTestsMenuOwner";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                    wc.hInstance, nullptr);

        std::vector<HotkeyActionSpec> actions = NoopActions();
        actions[0].action = [run] { if (run->in_menu) run->window_hotkeys_in_menu++; };
        actions[1].action = [run] { run->thread_hotkeys++; };
        HotkeyRegistry reg(std::move(actions), HotkeyPolicy::kRegisterHotKey);
        reg.SetNotifyWindow(hwnd);
        reg.ApplyPending();
        *registered = reg.Status().bindings.size() == 4 && reg.Status().bindings[0].ok;
        run->reg = &reg;

        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, L"Item");
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, 0, 0, 0, hwnd, nullptr);
        DestroyMenu(menu);

        // The engine's own pump after the menu: a dropped thread message must not still be queued.
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY) reg.DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
            else DispatchMessageW(&msg);
        }
        run->reg = nullptr;
        reg.Shutdown();
        DestroyWindow(hwnd);
    }
    SetThreadDesktop(original);
    CloseDesktop(desk);
}

}  // namespace

TEST_CASE("hotkey registry: a press during the tray menu's modal loop still fires") {
    MenuRun run;
    bool    registered = false;
    g_menu_run = &run;
    std::thread(RunMenuOnOwnDesktop, &run, &registered).join();
    g_menu_run = nullptr;
    REQUIRE(run.entered);  // the menu's loop really ran
    CHECK(registered);
    CHECK(run.window_hotkeys_in_menu == 1);
    CHECK(run.thread_hotkeys == 0);
}

namespace {
std::atomic<bool> g_fake_combo_down{false};
std::atomic<int>  g_fake_combo_polls{0};  // one per pass of the poll loop: it reads the key once
std::atomic<int>  g_fake_vk{VK_F20};
std::atomic<UINT> g_fake_mods{static_cast<UINT>(MOD_ALT)};

SHORT FakeKeyState(int vk) {
    if (vk == g_fake_vk.load()) ++g_fake_combo_polls;
    if (!g_fake_combo_down.load()) return 0;
    const UINT mods = g_fake_mods.load();
    bool       down = vk == g_fake_vk.load();
    if (!down && (mods & MOD_ALT) && (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU)) down = true;
    if (!down && (mods & MOD_CONTROL) && (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)) down = true;
    if (!down && (mods & MOD_SHIFT) && (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)) down = true;
    if (!down && (mods & MOD_WIN) && (vk == VK_LWIN || vk == VK_RWIN)) down = true;
    return down ? static_cast<SHORT>(0x8000) : 0;
}

void ResetFake() {
    g_fake_combo_down.store(false);
    g_fake_vk.store(VK_F20);
    g_fake_mods.store(static_cast<UINT>(MOD_ALT));
}

// The pump loop's job, until `done` or a timeout far beyond any scheduling delay.
template <typename Done>
void PumpUntil(HotkeyManager& manager, Done done) {
    const ULONGLONG end = GetTickCount64() + 10000;
    while (GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY) manager.DispatchWmHotkey(msg.wParam, msg.lParam, msg.time);
        }
        if (done()) return;
        Sleep(5);
    }
}

// Waits out `polls` more passes of the poll loop. The first may have read the key before the
// caller changed it, so a pass that is sure to see a change needs polls >= 2.
void PumpPolls(HotkeyManager& manager, int polls) {
    const int target = g_fake_combo_polls.load() + polls;
    PumpUntil(manager, [&] { return g_fake_combo_polls.load() >= target; });
}
}  // namespace

// The action touches state only the pump thread owns (Tray's UI process handle), so a polled press
// must not run it on the poll thread.
TEST_CASE("hotkey manager: a polled press runs on the pump thread, once per press") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);  // this thread gets its message queue
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    g_fake_combo_down = false;
    {
        int   fired = 0;
        DWORD fired_on = 0;
        HotkeyManager manager(HotkeyPolicy::kPolling);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] {
            ++fired;
            fired_on = GetCurrentThreadId();
        }}).via_polling);

        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 1; });
        PumpPolls(manager, 10);  // held throughout: no repeat
        CHECK(fired == 1);
        CHECK(fired_on == GetCurrentThreadId());

        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 2; });
        CHECK(fired == 2);
        manager.UnregisterAll();
    }
    g_fake_combo_down = false;
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// ShadowPlay holding Alt+F10 is the common case: under auto the binding must still work, by the LL hook.
TEST_CASE("hotkey manager: under auto a combo another registration holds falls back to the LL hook") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
    REQUIRE(RegisterHotKey(nullptr, 0x7001, mods | MOD_NOREPEAT, VK_F21));  // the "other app"
    {
        HotkeyManager manager(HotkeyPolicy::kAuto);
        const auto result = manager.Register(7, HotkeyBinding{"test", mods, VK_F21, [] {}});
        CHECK(result.ok);
        CHECK(result.via_ll_hook);
        CHECK_FALSE(result.via_register_hotkey);  // the other app really holds it
        CHECK(result.via_polling);                // ...but the watchdog leg still runs
        manager.UnregisterAll();

        HotkeyManager strict(HotkeyPolicy::kRegisterHotKey);
        CHECK_FALSE(strict.Register(8, HotkeyBinding{"test", mods, VK_F21, [] {}}).ok);
    }
    UnregisterHotKey(nullptr, 0x7001);
}

TEST_CASE("press pairing: one press fires once whichever report comes first or alone") {
    {
        PressPairing p;  // delivered, then polled 20 ms later
        CHECK(p.Delivered(1000));
        CHECK_FALSE(p.Polled(1020));
    }
    {
        PressPairing p;  // the poll read the key before WM_HOTKEY was posted
        CHECK(p.Polled(1000));
        CHECK_FALSE(p.Delivered(1001));
    }
    {
        PressPairing p;  // a game keeps WM_HOTKEY away: every polled press fires
        CHECK(p.Polled(1000));
        CHECK(p.Polled(1150));
        CHECK(p.Polled(1300));
    }
    {
        PressPairing p;  // a tap too short for the poll: every delivered press fires
        CHECK(p.Delivered(1000));
        CHECK(p.Delivered(1100));
    }
    {
        PressPairing p;  // two quick presses, both reported twice
        CHECK(p.Delivered(1000));
        CHECK_FALSE(p.Polled(1015));
        CHECK(p.Delivered(1120));
        CHECK_FALSE(p.Polled(1130));
    }
    {
        PressPairing p;  // a report far from the last one is a new press
        CHECK(p.Delivered(1000));
        CHECK(p.Polled(1000 + PressPairing::kPollLagMs + 1));
    }
    {
        PressPairing p;  // a polled press, then a separate one the game let through
        CHECK(p.Polled(1000));
        CHECK(p.Delivered(1000 + PressPairing::kPollLeadMs + 1));
        CHECK_FALSE(p.Polled(1000 + PressPairing::kPollLeadMs + 20));  // ...whose poll it absorbs
    }
    {
        PressPairing p;  // GetTickCount wraps
        CHECK(p.Delivered(0xFFFFFFF0u));
        CHECK_FALSE(p.Polled(0x10u));
    }
    {
        PressPairing p;  // three legs, one press: fires once in any order
        p.Expect((1u << 0) | (1u << 1) | (1u << 2));
        CHECK(p.Hooked(1000));
        CHECK_FALSE(p.Report(HotkeySource::RegisterHotKey, 1010));
        CHECK_FALSE(p.Report(HotkeySource::Poll, 1020));
        CHECK(p.Hooked(1030));  // the same leg again: a new press, not an echo
    }
    {
        PressPairing p;  // boundaries in both directions
        CHECK(p.Polled(1000));
        CHECK_FALSE(p.Delivered(1000 + static_cast<DWORD>(PressPairing::kPollLeadMs)));
        PressPairing q;
        CHECK(q.Delivered(1000));
        CHECK_FALSE(q.Polled(1000 + static_cast<DWORD>(PressPairing::kPollLagMs)));
    }
}

// Under auto all legs run in parallel (hotkeys.h): the poll thread is the watchdog/detector
// even when the LL hook is live, and a press only it can see (here: the fake key state, which
// the real hook never sees) still fires exactly once.
TEST_CASE("hotkey manager: under auto the poll watchdog runs alongside the hook and fires once") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kAuto);
        const auto result = manager.Register(11, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }});
        REQUIRE(result.ok);
        CHECK(result.via_ll_hook);
        CHECK(result.via_polling);
        const int polls_before = g_fake_combo_polls.load();
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 1; });
        CHECK(fired == 1);
        CHECK(g_fake_combo_polls.load() > polls_before);  // the watchdog really is polling
        PumpPolls(manager, 5);                            // held: no repeat fire
        CHECK(fired == 1);
        g_fake_combo_down = false;
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

TEST_CASE("hotkey registry: an unknown method falls back to the default, auto") {
    bool known = true;
    CHECK(ParseHotkeyPolicy("nonsense", &known) == HotkeyPolicy::kAuto);
    CHECK_FALSE(known);
    CHECK(ParseHotkeyPolicy(Config{}.hotkeys_backend, &known) == HotkeyPolicy::kAuto);
    CHECK(known);
    CHECK(ParseHotkeyPolicy("poll", &known) == HotkeyPolicy::kPolling);
    CHECK(known);
}

// The LL hook sees the raw keystroke stream before any window claims it, so a combo pressed
// while some other app is in front still fires — and, like every backend, the action runs on
// the pump thread (the hook only posts WM_HOTKEY), once per press (no key-repeat spam).
TEST_CASE("hotkey manager: an LL-hook press fires on the pump thread, once per press") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);  // this thread gets its message queue
    auto send = [](WORD vk, bool down) {
        INPUT in{};
        in.type       = INPUT_KEYBOARD;
        in.ki.wVk     = vk;
        in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        SendInput(1, &in, sizeof(in));
    };
    int   fired = 0;
    DWORD fired_on = 0;
    HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
    REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_CONTROL | MOD_ALT | MOD_SHIFT, VK_F19, [&] {
        ++fired;
        fired_on = GetCurrentThreadId();
    }}).via_ll_hook);

    send(VK_CONTROL, true);
    send(VK_MENU, true);
    send(VK_SHIFT, true);
    send(VK_F19, true);
    PumpUntil(manager, [&] { return fired == 1; });
    CHECK(fired == 1);
    CHECK(fired_on == GetCurrentThreadId());
    send(VK_F19, true);  // a held key's repeat: the hook's own no-repeat edge must swallow it
    PumpUntil(manager, [&] { return fired >= 2; });
    CHECK(fired == 1);
    send(VK_F19, false);
    send(VK_SHIFT, false);
    send(VK_MENU, false);
    send(VK_CONTROL, false);
    send(VK_CONTROL, true);
    send(VK_MENU, true);
    send(VK_SHIFT, true);
    send(VK_F19, true);
    PumpUntil(manager, [&] { return fired == 2; });
    CHECK(fired == 2);
    send(VK_F19, false);
    send(VK_SHIFT, false);
    send(VK_MENU, false);
    send(VK_CONTROL, false);
    manager.UnregisterAll();
}

// A bound combo is reserved like RegisterHotKey reserves it: the hook consumes the trigger key's
// key-down, its auto-repeats and its key-up, so the foreground app never gets them (Alt+Z opens
// the overlay instead of typing "z" into the open chat). Keys no binding claims — including the
// trigger key with a different modifier set — pass through untouched.
TEST_CASE("hotkey manager: the LL hook consumes a bound combo's key and passes everything else") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);  // this thread gets its message queue
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    g_fake_combo_down = false;
    const auto pass = [](WPARAM msg, LPARAM lparam) { return CallNextHookEx(nullptr, HC_ACTION, msg, lparam); };
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_ll_hook);

        KBDLLHOOKSTRUCT kb{};
        kb.vkCode = VK_F20;
        const LPARAM f20 = reinterpret_cast<LPARAM>(&kb);

        // No Alt held: plain F20 is not the combo, so the foreground app keeps it.
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) == pass(WM_KEYDOWN, f20));
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, f20) == pass(WM_KEYUP, f20));

        // Alt arrives (the hook tracks modifiers from the stream), then F20: the combo fires.
        kb.vkCode = VK_MENU;
        const LPARAM menu = reinterpret_cast<LPARAM>(&kb);
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_SYSKEYDOWN, menu) == pass(WM_SYSKEYDOWN, menu));
        kb.vkCode = VK_F20;
        g_fake_combo_down = true;  // FakeKeyState reports Alt + F20 held (for the poll leg)
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) != pass(WM_KEYDOWN, f20));
        PumpUntil(manager, [&] { return fired == 1; });
        CHECK(fired == 1);

        // Auto-repeat while held: still consumed (and does not fire again), even after Alt is let
        // go while F20 stays down.
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_SYSKEYDOWN, f20) != pass(WM_SYSKEYDOWN, f20));
        g_fake_combo_down = false;
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) != pass(WM_KEYDOWN, f20));
        PumpUntil(manager, [end = GetTickCount64() + 60] { return GetTickCount64() >= end; });
        CHECK(fired == 1);

        // The key-up of the consumed press is consumed too; one whose down was never consumed isn't.
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, f20) != pass(WM_KEYUP, f20));
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, f20) == pass(WM_KEYUP, f20));

        // Any other key is never touched.
        kb.vkCode = 'A';
        const LPARAM a = reinterpret_cast<LPARAM>(&kb);
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, a) == pass(WM_KEYDOWN, a));
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, a) == pass(WM_KEYUP, a));

        // The next press fires again and is consumed again.
        kb.vkCode = VK_F20;
        g_fake_combo_down = true;
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) != pass(WM_KEYDOWN, f20));
        PumpUntil(manager, [&] { return fired == 2; });
        CHECK(fired == 2);
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, f20) != pass(WM_KEYUP, f20));
        manager.UnregisterAll();
    }
    g_fake_combo_down = false;
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// A trigger the foreground app already saw (pressed before its modifiers arrived) must never
// fire late or be partly consumed: the repeat and the key-up pass, so no stuck key either way.
TEST_CASE("hotkey manager: a trigger seen with wrong modifiers never fires when they arrive late") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    const auto pass = [](WPARAM msg, LPARAM lparam) { return CallNextHookEx(nullptr, HC_ACTION, msg, lparam); };
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_ll_hook);
        KBDLLHOOKSTRUCT kb{};
        const auto send = [&](UINT vk, WPARAM msg) {
            kb.vkCode = static_cast<WORD>(vk);
            const LPARAM p = reinterpret_cast<LPARAM>(&kb);
            return HotkeyManager::LowLevelKeyboardProc(HC_ACTION, msg, p) == pass(msg, p);
        };
        CHECK(send(VK_F20, WM_KEYDOWN));  // no Alt: the foreground app sees this press
        CHECK(send(VK_MENU, WM_SYSKEYDOWN));
        g_fake_combo_down = true;  // poll sees Alt+F20 now, but the press is passed already
        CHECK(send(VK_F20, WM_KEYDOWN));  // repeat while arriving modifiers held: still passed
        PumpPolls(manager, 3);
        CHECK(fired == 0);
        CHECK(send(VK_F20, WM_KEYUP));
        CHECK(send(VK_MENU, WM_SYSKEYUP));
        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        // A fresh press with Alt already down fires and is consumed whole.
        g_fake_mods = MOD_ALT;
        CHECK(send(VK_MENU, WM_SYSKEYDOWN));
        g_fake_combo_down = true;
        CHECK_FALSE(send(VK_F20, WM_KEYDOWN));
        PumpUntil(manager, [&] { return fired == 1; });
        CHECK(fired == 1);
        CHECK_FALSE(send(VK_F20, WM_KEYUP));
        CHECK(send(VK_MENU, WM_SYSKEYUP));
        g_fake_combo_down = false;
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// Extra modifiers never match (exact-match like RegisterHotKey), and the press passes whole.
TEST_CASE("hotkey manager: a superset of modifiers passes the trigger through") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    const auto pass = [](WPARAM msg, LPARAM lparam) { return CallNextHookEx(nullptr, HC_ACTION, msg, lparam); };
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_ll_hook);
        KBDLLHOOKSTRUCT kb{};
        const auto send = [&](UINT vk, WPARAM msg) {
            kb.vkCode = static_cast<WORD>(vk);
            const LPARAM p = reinterpret_cast<LPARAM>(&kb);
            return HotkeyManager::LowLevelKeyboardProc(HC_ACTION, msg, p) == pass(msg, p);
        };
        CHECK(send(VK_CONTROL, WM_KEYDOWN));
        CHECK(send(VK_MENU, WM_SYSKEYDOWN));
        g_fake_mods        = static_cast<UINT>(MOD_ALT | MOD_CONTROL);
        g_fake_combo_down  = true;
        CHECK(send(VK_F20, WM_KEYDOWN));  // Ctrl+Alt+F20 is not Alt+F20
        PumpPolls(manager, 3);
        CHECK(fired == 0);
        CHECK(send(VK_F20, WM_KEYUP));
        CHECK(send(VK_MENU, WM_SYSKEYUP));
        CHECK(send(VK_CONTROL, WM_KEYUP));
        g_fake_combo_down = false;
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// Held when the binding goes live: no fire and no partial consumption until released+repressed.
TEST_CASE("hotkey manager: a combo held at register does not fire until it cycles") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    g_fake_combo_down = true;  // Alt+F20 already held before Register
    const auto pass = [](WPARAM msg, LPARAM lparam) { return CallNextHookEx(nullptr, HC_ACTION, msg, lparam); };
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_ll_hook);
        KBDLLHOOKSTRUCT kb{};
        kb.vkCode = VK_F20;
        const LPARAM f20 = reinterpret_cast<LPARAM>(&kb);
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) == pass(WM_KEYDOWN, f20));
        PumpPolls(manager, 3);
        CHECK(fired == 0);
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYUP, f20) == pass(WM_KEYUP, f20));
        g_fake_combo_down = false;
        PumpPolls(manager, 2);
        // Alt is still tracked from the install seed, so the re-press is the combo.
        CHECK(HotkeyManager::LowLevelKeyboardProc(HC_ACTION, WM_KEYDOWN, f20) != pass(WM_KEYDOWN, f20));
        PumpUntil(manager, [&] { return fired == 1; });
        CHECK(fired == 1);
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// While Settings records a new combo the gate passes everything at once and drops queued
// presses, without waiting for ApplyPending to unregister.
TEST_CASE("hotkey manager: the suspend gate passes keys through and drops queued presses") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    const auto pass = [](WPARAM msg, LPARAM lparam) { return CallNextHookEx(nullptr, HC_ACTION, msg, lparam); };
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_ll_hook);
        KBDLLHOOKSTRUCT kb{};
        const auto send = [&](UINT vk, WPARAM msg) {
            kb.vkCode = static_cast<WORD>(vk);
            const LPARAM p = reinterpret_cast<LPARAM>(&kb);
            return HotkeyManager::LowLevelKeyboardProc(HC_ACTION, msg, p) == pass(msg, p);
        };
        CHECK(send(VK_MENU, WM_SYSKEYDOWN));
        g_fake_combo_down = true;
        manager.SetSuspendGate(true);
        CHECK(send(VK_F20, WM_KEYDOWN));  // passes: the capture control must see it
        manager.DispatchWmHotkey(9, HotkeyManager::kHookTag, GetTickCount());
        CHECK(fired == 0);
        manager.SetSuspendGate(false);
        manager.DispatchWmHotkey(9, HotkeyManager::kHookTag, GetTickCount());
        CHECK(fired == 1);
        CHECK(send(VK_MENU, WM_SYSKEYUP));
        g_fake_combo_down = false;
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

// Windows can silently remove the hook (timeout); the watchdog's reinstall message restores it
// and the combo fires again through the real hook.
TEST_CASE("hotkey manager: a silently lost LL hook reinstalls and fires again") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);  // this thread gets its message queue
    auto send = [](WORD vk, bool down) {
        INPUT in{};
        in.type       = INPUT_KEYBOARD;
        in.ki.wVk     = vk;
        in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        SendInput(1, &in, sizeof(in));
    };
    int fired = 0;
    HotkeyManager manager(HotkeyPolicy::kLowLevelHook);
    REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F19, [&] { ++fired; }}).via_ll_hook);
    CHECK(manager.HookInstalledForTest());
    manager.SimulateHookLossForTest();
    CHECK_FALSE(manager.HookInstalledForTest());
    manager.DispatchWmHotkey(0, HotkeyManager::kReinstallTag, GetTickCount());
    CHECK(manager.HookInstalledForTest());
    send(VK_MENU, true);
    send(VK_F19, true);
    PumpUntil(manager, [&] { return fired == 1; });
    CHECK(fired == 1);
    send(VK_F19, false);
    send(VK_MENU, false);
    manager.UnregisterAll();
}

// Toggling a modifier while the trigger is held must not re-fire a polled press (the poll edge
// unlatches only on the trigger's release, like the hook's).
TEST_CASE("hotkey manager: toggling a modifier while a polled trigger is held does not re-fire") {
    MSG unused;
    PeekMessageW(&unused, nullptr, 0, 0, PM_NOREMOVE);
    HotkeyManager::SetKeyStateForTest(&FakeKeyState);
    ResetFake();
    {
        int fired = 0;
        HotkeyManager manager(HotkeyPolicy::kPolling);
        REQUIRE(manager.Register(9, HotkeyBinding{"test", MOD_ALT, VK_F20, [&] { ++fired; }}).via_polling);
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 1; });
        g_fake_mods.store(0);
        PumpPolls(manager, 4);
        CHECK(fired == 1);
        g_fake_mods.store(static_cast<UINT>(MOD_ALT));
        PumpPolls(manager, 4);
        CHECK(fired == 1);
        g_fake_combo_down = false;
        PumpPolls(manager, 3);
        g_fake_combo_down = true;
        PumpUntil(manager, [&] { return fired == 2; });
        CHECK(fired == 2);
        g_fake_combo_down = false;
        manager.UnregisterAll();
    }
    ResetFake();
    HotkeyManager::SetKeyStateForTest(nullptr);
}

TEST_CASE("hotkey registry: a suspend lapses on its own") {
    HotkeyRegistry reg(NoopActions(), HotkeyPolicy::kPolling);
    reg.SetSuspendLeaseMsForTest(50);
    reg.RequestSuspend(true);
    reg.ApplyPending();
    CHECK(reg.Status().suspended);
    Sleep(120);
    reg.ApplyPending();  // the engine's 1 s lease timer does this
    CHECK_FALSE(reg.Status().suspended);
    CHECK(reg.Status().bindings.size() == 4);
}

}  // namespace ombra::test
