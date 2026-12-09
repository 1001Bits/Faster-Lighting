// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Lab.h"

#include "FrameClock.h"
#include "LightDetail.h"
#include "LightLinking.h"
#include "Settings.h"

#include <cmath>
#include <thread>

namespace fl::lab {
namespace {
// The development toggle (the toggle key, or the lab timer). [Lab] TogglePart picks what it switches: "hidden" or "dead"
// (light detail's hidden or dead lights), light linking otherwise.
// The whole mod at once: every light-detail and volumetric setting goes to the game's behaviour and back, and light
// linking switches between on and vanilla. The values from the INI are restored when it comes back on.
void ToggleAll(fl::Settings& s) {
    static bool off = false;
    static fl::Settings saved;
    off = !off;
    if (off) {
        saved = s;
        s.detailDeadLights = s.detailCompactZeroLights = s.detailHiddenLights = false;
        s.detailMinPixels = s.detailFadePixels = 0.0f;
        s.volumetricEvery = 1;
        s.volumetricSinglePassSum = 0;
        s.volumetricFastBlur = false;
        s.volumetricSkipUnseenOn = false;
        detail::Reset();
    } else {
        s.detailDeadLights = saved.detailDeadLights;
        s.detailCompactZeroLights = saved.detailCompactZeroLights;
        s.detailHiddenLights = saved.detailHiddenLights;
        s.detailMinPixels = saved.detailMinPixels;
        s.detailFadePixels = saved.detailFadePixels;
        s.volumetricEvery = saved.volumetricEvery;
        s.volumetricSinglePassSum = saved.volumetricSinglePassSum;
        s.volumetricFastBlur = saved.volumetricFastBlur;
        s.volumetricSkipUnseenOn = saved.volumetricSkipUnseenOn;
    }
    if (s.linkMode == fl::LinkMode::On) linking::Toggle();  // linking follows only when the INI has it on
    logger::info("Development toggle: Faster Lighting {} (light linking {}, dead lights {}, compact zero {}, hidden lights {}, small lights {}/{} px, "
                 "volumetric sum {}, fast blur {}, skip unseen {}, every {} frame(s))",
                 off ? "off" : "on", linking::ModeName(), s.detailDeadLights, s.detailCompactZeroLights, s.detailHiddenLights, s.detailMinPixels,
                 s.detailFadePixels, s.volumetricSinglePassSum, s.volumetricFastBlur, s.volumetricSkipUnseenOn, s.volumetricEvery);
    RE::SendHUDMessage::ShowHUDMessage(off ? "Faster Lighting OFF (vanilla)" : "Faster Lighting ON");
}

void DevelopmentToggle() {
    auto& s = fl::MutableSettings();
    if (s.labTogglePart == "all") {
        ToggleAll(s);
    } else if (s.labTogglePart == "hidden") {
        s.detailHiddenLights = !s.detailHiddenLights;
        if (!s.detailHiddenLights) detail::Reset();
        logger::info("Development toggle: hidden lights {}", s.detailHiddenLights ? "on" : "off");
    } else if (s.labTogglePart == "volumetric") {
        s.volumetricEvery = s.volumetricEvery > 1 ? 1 : 2;
        logger::info("Development toggle: volumetric lighting updated every {} frame(s)", s.volumetricEvery);
    } else if (s.labTogglePart == "volumesum") {
        s.volumetricSinglePassSum = s.volumetricSinglePassSum == 1 ? 0 : 1;
        logger::info("Development toggle: volumetric single-pass sum {}", s.volumetricSinglePassSum == 1 ? "on" : "off");
    } else if (s.labTogglePart == "fastblur") {
        s.volumetricFastBlur = !s.volumetricFastBlur;
        logger::info("Development toggle: volumetric fast blur {}", s.volumetricFastBlur ? "on" : "off");
    } else if (s.labTogglePart == "compactzero") {
        s.detailCompactZeroLights = !s.detailCompactZeroLights;
        logger::info("Development toggle: compact zero-weight lights {}", s.detailCompactZeroLights ? "on" : "off");
    } else if (s.labTogglePart == "lightcap") {
        s.labLightCapOn = !s.labLightCapOn;
        logger::info("Development toggle: light cap {} (at most {} point lights besides shadow lamps per draw)", s.labLightCapOn ? "on" : "off",
                     s.labLightCap);
    } else if (s.labTogglePart == "skipunseen") {
        s.volumetricSkipUnseenOn = !s.volumetricSkipUnseenOn;
        logger::info("Development toggle: volumetric skip unseen {}", s.volumetricSkipUnseenOn ? "on" : "off");
    } else if (s.labTogglePart == "dead") {
        s.detailDeadLights = !s.detailDeadLights;
        if (!s.detailDeadLights) detail::Reset();
        logger::info("Development toggle: dead lights {}", s.detailDeadLights ? "on" : "off");
    } else {
        linking::Toggle();
    }
}

// [Lab]: console commands from SKSE's task queue (main thread), as typed into the console. SKSE holds that queue's lock while
// its tasks run, so a coc there loads the cell under the lock: beside Engine Fixes, whose loader threads queue tasks
// (DoublePerkApply), that deadlocked (Dump Diver, 2026-11-29), so there the UI task queue runs them. The UI queue left the
// null-headset VR lab's coc late or its fade-in black (block 143), so it is not used otherwise.
void RunConsole(const std::string& commands) {
    const auto queue = [](auto&& task) {
        if (GetModuleHandleW(L"EngineFixes.dll")) SKSE::GetTaskInterface()->AddUITask(std::forward<decltype(task)>(task));
        else SKSE::GetTaskInterface()->AddTask(std::forward<decltype(task)>(task));
    };
    queue([commands] {
        auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
        std::size_t start = 0;
        while (start <= commands.size()) {
            const auto end = std::min(commands.find(';', start), commands.size());
            auto command = commands.substr(start, end - start);
            start = end + 1;
            std::erase_if(command, [](char c) { return c == '\r' || c == '\n'; });
            while (!command.empty() && command.front() == ' ') command.erase(command.begin());
            if (command.empty()) continue;
            // save/load go through the game's save manager (a console "save" run as a script writes nothing on Skyrim VR).
            if (command.starts_with("save ") || command.starts_with("load ")) {
                if (auto* manager = RE::BGSSaveLoadManager::GetSingleton()) {
                    const auto name = command.substr(5);
                    if (command[0] == 's') manager->Save(name.c_str());
                    else manager->Load(name.c_str());
                    logger::info("Lab launch: ran \"{}\" (save manager)", command);
                }
                continue;
            }
            auto* script = factory ? factory->Create() : nullptr;
            if (!script) return;
            script->SetCommand(command);
            script->CompileAndRun(nullptr);
            delete script;
            logger::info("Lab launch: ran \"{}\"", command);
        }
    });
}
// [Lab]: a main-thread task that logs where the game is (the timer thread notes when such tasks stop running).
std::atomic<std::uint32_t> heartbeatsSent{0}, heartbeatsRun{0};
void Heartbeat() {
    const auto sent = ++heartbeatsSent;
    if (sent > heartbeatsRun.load() + 1)
        logger::info("Lab heartbeat: the main thread has run none of the last {} tasks", sent - 1 - heartbeatsRun.load());
    SKSE::GetTaskInterface()->AddTask([] {
        ++heartbeatsRun;
        auto* ui = RE::UI::GetSingleton();
        std::string open;
        if (ui)
            for (auto& [name, entry] : ui->menuMap)
                if (entry.menu && ui->IsMenuOpen(name.c_str())) open += std::format(" {}", name.c_str());
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* cell = player ? player->GetParentCell() : nullptr;
        logger::info("Lab heartbeat: cell {}, game paused {}, menus open:{}", cell ? cell->GetFormEditorID() : "none", ui && ui->GameIsPaused(),
                     open.empty() ? " none" : open);
    });
}

// [Lab] WalkSeconds: holds the movement key the way the lab probe does on SE/AE (a button event sent to the game's input
// sinks), so a Skyrim VR run can walk. The player's position is logged at each turn, as proof that it moved.
void WalkKey(bool forward, bool down, float heldSecs) {
    SKSE::GetTaskInterface()->AddTask([forward, down, heldSecs] {
        auto* devices = RE::BSInputDeviceManager::GetSingleton();
        auto* events = RE::UserEvents::GetSingleton();
        if (!devices || !events) return;
        const std::uint32_t key = forward ? 17 : 31;  // W, S
        auto* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kKeyboard, forward ? events->forward : events->back, key, down ? 1.0f : 0.0f, heldSecs);
        if (!event) return;
        RE::InputEvent* head = event;
        devices->SendEvent(&head);
        delete event;
        if (down)
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                const auto at = player->GetPosition();
                logger::info("Lab walk: {} from ({:.0f}, {:.0f}, {:.0f})", forward ? "forward" : "back", at.x, at.y, at.z);
            }
    });
}

// [Lab] Shots: presses the game's screenshot key (Print Screen) the way WalkKey presses W, for runs without the lab probe.
void ScreenshotKey() {
    SKSE::GetTaskInterface()->AddTask([] {
        auto* devices = RE::BSInputDeviceManager::GetSingleton();
        auto* events = RE::UserEvents::GetSingleton();
        if (!devices || !events) return;
        for (const float value : {1.0f, 0.0f}) {
            auto* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kKeyboard, events->screenshot, 0xB7, value, value ? 0.0f : 0.1f);
            if (!event) return;
            RE::InputEvent* head = event;
            devices->SendEvent(&head);
            delete event;
        }
        logger::info("Lab screenshot taken");
    });
}

// [Lab] SwayDegrees: the player's heading swings around where it started (a stand-in for head movement on VR), its phase
// restarting with every window so the screenshot at each window's end is taken from the same heading.
std::atomic<std::int64_t> swayEpoch{0};
float SwayRadians(float degrees, float seconds) {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() -
                     static_cast<double>(swayEpoch.load()) / 1e9;
    return static_cast<float>(degrees * 3.14159265358979 / 180.0 * std::sin(6.28318530717959 * t / seconds));
}
// Skyrim VR: the game turns the player to the headset every frame, so a heading set from here does not turn the view. The
// lab sways the headset itself instead: the poses OpenVR hands the game (IVRCompositor_022::WaitGetPoses and GetLastPoses,
// slots 2 and 3; TrackedDevicePose_t is 80 bytes, its first member the 3x4 device-to-tracking matrix) are turned about the
// vertical axis (OpenVR's +Y), as a head turning would.
using PosesFn = int(__fastcall*)(void* self, void* render, std::uint32_t renderCount, void* game, std::uint32_t gameCount);
PosesFn originalWaitPoses = nullptr, originalLastPoses = nullptr;
float swayDegrees = 0.0f, swaySeconds = 3.0f, headHeight = 0.0f;  // headHeight: metres added to the headset's height (the null headset sits on the floor)
void TurnPoses(void* poses, std::uint32_t count) {
    if (!poses || !count) return;
    const float a = SwayRadians(swayDegrees, swaySeconds), c = std::cos(a), s = std::sin(a);
    auto* m = static_cast<float*>(poses);  // device 0 is the headset
    for (int col = 0; col < 4; ++col) {
        const float x = m[0 * 4 + col], z = m[2 * 4 + col];
        m[0 * 4 + col] = c * x + s * z;
        m[2 * 4 + col] = -s * x + c * z;
    }
    m[1 * 4 + 3] += headHeight;
}
int __fastcall WaitPosesThunk(void* self, void* render, std::uint32_t renderCount, void* game, std::uint32_t gameCount) {
    const int result = originalWaitPoses(self, render, renderCount, game, gameCount);
    TurnPoses(render, renderCount);
    TurnPoses(game, gameCount);
    return result;
}
int __fastcall LastPosesThunk(void* self, void* render, std::uint32_t renderCount, void* game, std::uint32_t gameCount) {
    const int result = originalLastPoses(self, render, renderCount, game, gameCount);
    TurnPoses(render, renderCount);
    TurnPoses(game, gameCount);
    return result;
}
bool SwayHeadset(float degrees, float seconds) {
    swayDegrees = degrees;
    headHeight = fl::GetSettings().labHeadHeight;
    swaySeconds = seconds;
    using GetInterfaceFn = void*(__cdecl*)(const char* version, int* error);
    auto* openvr = GetModuleHandleW(L"openvr_api.dll");
    auto get = openvr ? reinterpret_cast<GetInterfaceFn>(GetProcAddress(openvr, "VR_GetGenericInterface")) : nullptr;
    int error = 0;
    void* compositor = get ? get("IVRCompositor_022", &error) : nullptr;
    if (!compositor) {
        logger::warn("Lab sway: no IVRCompositor_022 (error {}); the headset is not swayed", error);
        return false;
    }
    auto** table = *static_cast<void***>(compositor);
    originalWaitPoses = reinterpret_cast<PosesFn>(table[2]);
    originalLastPoses = reinterpret_cast<PosesFn>(table[3]);
    void* wait = reinterpret_cast<void*>(&WaitPosesThunk);
    void* last = reinterpret_cast<void*>(&LastPosesThunk);
    REL::safe_write(reinterpret_cast<std::uintptr_t>(&table[2]), &wait, sizeof(wait));
    REL::safe_write(reinterpret_cast<std::uintptr_t>(&table[3]), &last, sizeof(last));
    logger::info("Lab sway: the headset pose turns {:.1f} degrees either way every {:.1f} s, raised {:.2f} m (OpenVR poses)", degrees, seconds, headHeight);
    return true;
}
void StartSway(float degrees, float seconds) {
    if (REL::Module::IsVR()) {
        SwayHeadset(degrees, seconds);
        return;
    }
    std::thread([degrees, seconds] {
        float base = 0.0f;
        bool haveBase = false;
        for (;;) {
            std::this_thread::sleep_for(16ms);
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) continue;
            if (!haveBase) {
                base = player->data.angle.z;
                haveBase = true;
                logger::info("Lab sway: heading swings {:.1f} degrees either way every {:.1f} s", degrees, seconds);
            }
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() -
                             static_cast<double>(swayEpoch.load()) / 1e9;
            const float heading = base + static_cast<float>(degrees * 3.14159265358979 / 180.0 * std::sin(6.28318530717959 * t / seconds));
            SKSE::GetTaskInterface()->AddTask([heading] {
                if (auto* p = RE::PlayerCharacter::GetSingleton()) p->SetHeading(heading);
            });
        }
    }).detach();
}

// [Lab]: once the world loaded, switch on and off on a timer and quit at the end (a launch without console or input).
void StartLabTimer() {
    static std::atomic<bool> started{false};
    const auto& s = fl::GetSettings();
    if ((!s.labToggleSeconds && !s.labQuitSeconds) || started.exchange(true)) return;
    fl::frames::Install();  // the toggle windows count presented frames (on VR nothing else may have installed the clock)
    if (!s.labWorldConsole.empty()) RunConsole(s.labWorldConsole);
    swayEpoch = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s.labSwayDegrees > 0.0f) StartSway(s.labSwayDegrees, s.labSwaySeconds);
    std::thread([toggle = s.labToggleSeconds, quit = s.labQuitSeconds, walk = s.labWalkSeconds] {
        const auto begin = std::chrono::steady_clock::now();
        auto next = begin + std::chrono::seconds(toggle ? toggle : 1);
        auto turn = begin;
        bool forward = false;
        for (;;) {
            std::this_thread::sleep_for(200ms);
            const auto now = std::chrono::steady_clock::now();
            if (quit && now - begin >= std::chrono::seconds(quit)) {
                if (walk) WalkKey(forward, false, static_cast<float>(walk));
                RunConsole("qqq");
                return;
            }
            if (walk && now >= turn) {
                if (now != begin && turn != begin) WalkKey(forward, false, static_cast<float>(walk));
                forward = !forward;
                WalkKey(forward, true, 0.0f);
                turn = now + std::chrono::seconds(walk);
            }
            if (toggle && now >= next) {
                // Every window's frame rate, whatever is switched (a baseline run with the plugin off switches nothing).
                static std::uint64_t windowFrom = 0;
                static auto windowAt = begin;
                if (const auto frame = fl::frames::Count(); frame) {
                    const double seconds = std::chrono::duration<double>(now - windowAt).count();
                    if (windowFrom && frame > windowFrom && seconds > 0.0)
                        logger::info("Lab window: {} frames in {:.2f} s, {:.2f} ms/frame ({:.1f} FPS)", frame - windowFrom, seconds,
                                     1000.0 * seconds / static_cast<double>(frame - windowFrom), static_cast<double>(frame - windowFrom) / seconds);
                    windowFrom = frame;
                    windowAt = now;
                }
                if (fl::GetSettings().labShots) {
                    ScreenshotKey();
                    std::this_thread::sleep_for(500ms);  // the shot shows the window that is ending
                }
                Heartbeat();
                DevelopmentToggle();
                swayEpoch = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                next += std::chrono::seconds(toggle);
            }
        }
    }).detach();
}

class MenuWatch : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    static MenuWatch* Get() {
        static MenuWatch watch;
        return &watch;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        // [Lab]: the commands run once the main menu has stayed open, with no loading screen, for 5 s (Skyrim VR opens the
        // menu before this sink exists, loads its menu scene after, and ignores a coc sent meanwhile). The timer starts when
        // the loading screen those commands cause has closed and the main menu has not come back; if it comes back, the
        // commands go again (three tries).
        static std::atomic<bool> consoleQueued{false}, consoleSent{false}, worldLoading{false}, timerStarted{false};
        static std::atomic<int> tries{0};
        const bool lab = !fl::GetSettings().labConsole.empty();
        if (!a_event) return RE::BSEventNotifyControl::kContinue;
        const bool mainMenu = a_event->menuName == RE::MainMenu::MENU_NAME, loading = a_event->menuName == RE::LoadingMenu::MENU_NAME;
        if (lab && consoleSent.load() && !timerStarted.load() && mainMenu && a_event->opening && tries.load() < 3) {
            logger::info("Lab launch: the main menu came back; sending the commands again");
            consoleQueued = false;
            consoleSent = false;
            worldLoading = false;
        }
        if (lab && !consoleQueued.load() && ((a_event->opening && mainMenu) || (!a_event->opening && loading))) {
            consoleQueued = true;
            ++tries;
            std::thread([] {
                int settled = 0;
                for (int i = 0; i < 1200 && settled < 50; ++i) {
                    auto* ui = RE::UI::GetSingleton();
                    const bool ready = ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME) && !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
                    settled = ready ? settled + 1 : 0;
                    std::this_thread::sleep_for(100ms);
                }
                consoleSent = true;
                RunConsole(fl::GetSettings().labConsole);
            }).detach();
        } else if (loading && (consoleSent.load() || !lab) && (fl::GetSettings().labToggleSeconds || fl::GetSettings().labQuitSeconds)) {
            if (a_event->opening) {
                worldLoading = true;
            } else if (worldLoading.load() && RE::PlayerCharacter::GetSingleton() && RE::PlayerCharacter::GetSingleton()->GetParentCell()) {
                std::thread([] {
                    std::this_thread::sleep_for(3s);
                    auto* ui = RE::UI::GetSingleton();
                    if (!ui || ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;
                    // Skyrim VR: after a coc sent from the main menu the fade-in can stay black (the Fader Menu stays open, every
                    // screenshot black). A coc sent from the world fades in normally: send the commands again.
                    if (REL::Module::IsVR()) {
                        for (int i = 0; i < 50 && ui->IsMenuOpen("Fader Menu"); ++i) std::this_thread::sleep_for(100ms);
                        if (ui->IsMenuOpen("Fader Menu")) {  // a stuck fade also refuses saving: close the fader menu
                            if (auto* queue = RE::UIMessageQueue::GetSingleton())
                                queue->AddMessage(RE::FaderMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                            for (int i = 0; i < 30 && ui->IsMenuOpen("Fader Menu"); ++i) std::this_thread::sleep_for(100ms);
                            logger::info("Lab launch: the VR fade-in stayed black; closed the fader menu ({})",
                                         ui->IsMenuOpen("Fader Menu") ? "still open" : "closed");
                        }
                    }
                    // Skyrim VR sometimes loads only its main-menu room and drops the coc: send the commands again.
                    const auto* player = RE::PlayerCharacter::GetSingleton();
                    const auto* cell = player ? player->GetParentCell() : nullptr;
                    const char* cellId = cell ? cell->GetFormEditorID() : nullptr;
                    if (cellId && std::string_view(cellId).starts_with("VRPlayroom")) {
                        if (tries.fetch_add(1) < 3) {
                            logger::info("Lab launch: still in the VR menu room; sending the commands again");
                            RunConsole(fl::GetSettings().labConsole);
                        }
                        return;
                    }
                    if (timerStarted.exchange(true)) return;
                    logger::info("Lab launch: in the world; timer started");
                    StartLabTimer();
                }).detach();
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

class KeyWatch : public RE::BSTEventSink<RE::InputEvent*> {
public:
    static KeyWatch* Get() {
        static KeyWatch watch;
        return &watch;
    }
    RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override {
        const auto key = fl::GetSettings().toggleKey;
        for (auto* event = a_event ? *a_event : nullptr; event; event = event->next) {
            if (event->GetEventType() != RE::INPUT_EVENT_TYPE::kButton || event->GetDevice() != RE::INPUT_DEVICE::kKeyboard) continue;
            const auto* button = static_cast<const RE::ButtonEvent*>(event);
            if (button->GetIDCode() == key && button->IsDown()) {
                DevelopmentToggle();
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

}  // namespace

void Register() {
    if (auto* ui = RE::UI::GetSingleton()) ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuWatch::Get());
    if (fl::GetSettings().developmentControls && fl::GetSettings().toggleKey)
        if (auto* input = RE::BSInputDeviceManager::GetSingleton()) input->AddEventSink<RE::InputEvent*>(KeyWatch::Get());
}
}  // namespace fl::lab
