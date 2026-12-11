#pragma once
// Optional compatibility: hide this mod's HUD overlays while a web UI host has
// a page open.
//
// Prisma UI and Magelight UI draw their pages straight into the game's
// swapchain with their own Present hook, so anything this mod draws can land on
// top of the page. Neither host is a dependency: both APIs are resolved at
// runtime through the factories they export, and a missing DLL simply reports
// "no page open".
//
// Neither host publishes "is any page on screen"; both only report input, and a
// page routinely hands input back while its pixels stay up. Skygwent is the
// worked example: uiMode drops for a few seconds between hands, the game never
// pauses, and the parchment stays on screen under the radar.
//
// Magelight does let a third party read view state, though: GetViewInfo accepts
// ids it does not own (verified in game: Ok, with name and visibility), and
// ViewIds are small sequential integers. So the gate keeps an inventory of
// visible *interactive* views (clickThrough == false); a HUD view belonging to
// another mod is click-through and must not suppress the radar forever.
//
// Fallbacks, in order: the hosts' input signals, the game's pause state for
// hosts that freeze the world, and a short debounce. A hard cap stops any of them
// from hiding the radar indefinitely.

#include <Windows.h>
#include <winver.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include <RE/Skyrim.h>
#include <SKSE/API.h>

#include "MagelightUI_API.h"
#include "PrismaUI_API.h"

#if defined(_MSC_VER)
    #pragma comment(lib, "version.lib")
#endif

namespace WebUIGate {

    // Absorbs one frame of input hand-off noise between host and game.
    inline constexpr auto kDebounce = std::chrono::milliseconds(200);

    // Safety valve: nothing may hide the radar for longer than this without a
    // live input signal, whatever a host claims about visibility.
    inline constexpr auto kHardCap = std::chrono::seconds(20);

    // ViewIds observed in game are small sequential integers (21, 22, ...).
    // GetViewInfo returns InvalidView for ids that do not exist, so scanning a
    // bounded range is safe and cheap.
    inline constexpr std::uint64_t kProbeMaxId = 96;

    namespace detail {

        enum class Probe : std::uint8_t { Unknown, Ready, Disabled };

        // Game thread writes, render thread reads.
        inline std::atomic<bool> g_panelVisible{ false };
        inline std::atomic<bool> g_scanInFlight{ false };
        inline std::atomic<std::uint64_t> g_lastExitView{ 0 };

        inline const MAGELIGHT_API::MagelightApi4* Api4();

        // Walks the id range and records whether any interactive page is drawn.
        // a_log dumps every live view once, which doubles as the diagnostic for
        // "what is actually on screen during the gap".
        inline void ScanViews(bool a_log) {
            const auto* api = Api4();
            if (!api || !api->GetViewInfo) return;

            bool anyPanel = false;
            std::uint64_t newest = 0;

            for (std::uint64_t id = 1; id <= kProbeMaxId; ++id) {
                MAGELIGHT_API::ViewDesc desc{};
                desc.size = sizeof(MAGELIGHT_API::ViewDesc);
                if (api->GetViewInfo(id, &desc) != MAGELIGHT_API::Result::Ok) continue;

                newest = id;
                const bool holdsRadar = desc.startVisible && !desc.clickThrough;
                anyPanel = anyPanel || holdsRadar;

                if (a_log) {
                    logger::info("[WebUI] view {} \"{}\" visible={} clickThrough={} layer={}", id,
                                 desc.name ? desc.name : "?", desc.startVisible, desc.clickThrough,
                                 static_cast<std::int32_t>(desc.layer));
                }
            }

            g_panelVisible.store(anyPanel, std::memory_order_relaxed);
            if (a_log) {
                logger::info("[WebUI] view scan: newest id {} anyPanel={}", newest, anyPanel);
            }
        }

        inline void OnUIModeExit(std::uint64_t a_view) {
            g_lastExitView.store(a_view, std::memory_order_relaxed);
            // The view that released input hides itself, but a sibling view is
            // usually still up: rescan instead of trusting that one view.
            static std::atomic<bool> dumped{ false };
            ScanViews(!dumped.exchange(true));
        }

        inline const MAGELIGHT_API::MagelightApi4* Api4() {
            static const auto* api = []() -> const MAGELIGHT_API::MagelightApi4* {
                const auto* raw = reinterpret_cast<const MAGELIGHT_API::MagelightApi4*>(
                    MAGELIGHT_API::RequestApiRaw(MAGELIGHT_API::kApiVersion4));
                if (!raw) {
                    logger::info("[WebUI] Magelight v4 API unavailable; view inventory off");
                    return nullptr;
                }
                // 0.9.1+ multicast: every registered plugin hears every UI-mode
                // exit, with the ViewId that released it.
                if (raw->SetUIModeExitCallback) raw->SetUIModeExitCallback(&OnUIModeExit);
                return raw;
            }();
            return api;
        }

        // Refresh at most four times a second, on the game thread: the host's
        // view bookkeeping is not documented as render-thread safe.
        inline bool AnyPanelVisible() {
            static auto lastScan = std::chrono::steady_clock::now() - std::chrono::hours(1);
            const auto now = std::chrono::steady_clock::now();
            if (now - lastScan > std::chrono::milliseconds(250) && !g_scanInFlight.exchange(true)) {
                lastScan = now;
                if (auto* tasks = SKSE::GetTaskInterface()) {
                    tasks->AddTask([]() {
                        ScanViews(false);
                        g_scanInFlight.store(false);
                    });
                } else {
                    g_scanInFlight.store(false);
                }
            }
            return g_panelVisible.load(std::memory_order_relaxed);
        }

        // major * 10000 + minor * 100 + patch; 0 when the version cannot be read.
        inline std::uint32_t ModuleFileVersion(const wchar_t* a_dll) {
            const HMODULE mod = GetModuleHandleW(a_dll);
            if (!mod) return 0;

            wchar_t path[MAX_PATH]{};
            if (!GetModuleFileNameW(mod, path, MAX_PATH)) return 0;

            DWORD unused = 0;
            const DWORD size = GetFileVersionInfoSizeW(path, &unused);
            if (!size || size > 32 * 1024) return 0;

            std::byte buffer[32 * 1024];
            if (!GetFileVersionInfoW(path, 0, size, buffer)) return 0;

            VS_FIXEDFILEINFO* info = nullptr;
            UINT infoLen = 0;
            if (!VerQueryValueW(buffer, L"\\", reinterpret_cast<void**>(&info), &infoLen) || !info || !infoLen) {
                return 0;
            }

            return static_cast<std::uint32_t>(HIWORD(info->dwFileVersionMS)) * 10000u +
                   static_cast<std::uint32_t>(LOWORD(info->dwFileVersionMS)) * 100u +
                   static_cast<std::uint32_t>(HIWORD(info->dwFileVersionLS));
        }

        // Prisma UI 1.2.0 appended HasAnyActiveFocus() to the v1 interface, so an
        // older host has no such slot and calling through it would run off the
        // end of the vtable. Read the DLL version instead of trusting the header.
        inline constexpr std::uint32_t kPrismaFocusGateVersion = 10200;

        inline bool PrismaUIPageOpen() {
            static Probe state = Probe::Unknown;
            static PRISMA_UI_API::IVPrismaUI1* api = nullptr;

            if (state == Probe::Unknown) {
                api = PRISMA_UI_API::RequestPluginAPI<PRISMA_UI_API::IVPrismaUI1>();
                if (api) {
                    const auto version = ModuleFileVersion(L"PrismaUI.dll");
                    if (version && version < kPrismaFocusGateVersion) {
                        logger::warn("[WebUI] Prisma UI {} is older than 1.2.0; overlay gate off for it", version);
                        api = nullptr;
                        state = Probe::Disabled;
                    } else {
                        logger::info("[WebUI] Prisma UI detected; overlays hide while a page has focus");
                        state = Probe::Ready;
                    }
                }
                // Still Unknown when the host is not loaded yet: retried next frame.
            }

            if (state != Probe::Ready) return false;

            static bool previous = false;
            const bool open = api->HasAnyActiveFocus();
            if (open != previous) {
                previous = open;
                logger::info("[WebUI] Prisma focus={}", open);
            }
            return open;
        }

        inline bool MagelightPageOpen() {
            static Probe state = Probe::Unknown;
            static const MAGELIGHT_API::MagelightApi1* api = nullptr;

            if (state == Probe::Unknown) {
                api = MAGELIGHT_API::RequestApi(MAGELIGHT_API::kApiVersion1);
                if (api && api->IsUIModeActive) {
                    logger::info("[WebUI] Magelight UI {} detected; overlays hide while a page holds UI mode",
                                 api->hostVersion ? api->hostVersion : "?");
                    // Resolve v4 up front so the exit callback is registered before
                    // the first page opens.
                    Api4();
                    state = Probe::Ready;
                } else {
                    api = nullptr;
                }
            }

            if (state != Probe::Ready) return false;

            static bool previous = false;
            const bool open = api->IsUIModeActive();
            if (open != previous) {
                previous = open;
                logger::info("[WebUI] Magelight uiMode={}", open);
            }
            return open;
        }

        // Only meaningful for hosts that pause the world for a page: Skygwent's
        // panel does not, so this rides along and covers other pages.
        inline bool GamePaused() {
            auto* ui = RE::UI::GetSingleton();
            return ui && ui->GameIsPaused();
        }
    }

    // True while a Prisma UI / Magelight UI page is up.
    inline bool IsPageOpen() {
        static auto lastSignal = std::chrono::steady_clock::now();
        static bool latched = false;

        const auto now = std::chrono::steady_clock::now();
        const bool signal = detail::PrismaUIPageOpen() || detail::MagelightPageOpen();
        const bool paused = detail::GamePaused();
        if (signal) lastSignal = now;

        // Input handed back, but a page is still drawn.
        const bool pageOnScreen = !signal && !paused && detail::AnyPanelVisible();
        const bool capped = (now - lastSignal) > kHardCap;

        const bool held = !capped && (signal || paused || pageOnScreen || (now - lastSignal) < kDebounce);

        if (held != latched) {
            latched = held;
            if (held) {
                logger::info("[WebUI] overlay gate closed (signal={} paused={} onScreen={})", signal, paused,
                             pageOnScreen);
            } else {
                const auto heldFor =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSignal).count();
                logger::info("[WebUI] overlay gate released after {} ms of no signal", heldFor);
            }
        }
        return held;
    }
}
