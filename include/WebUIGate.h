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
// Neither host publishes "is any page on screen"; both only report input. A page
// may hand input back while its pixels stay up (Magelight's ExitUIMode drops the
// mode WITHOUT hiding; Prisma's Unfocus does the same to a view), and the log
// from Skygwent shows exactly that: uiMode flips off for a few seconds between
// hands while the parchment stays on screen and the game never pauses.
//
// So the gate uses three inputs, in order of precision:
//   1. Cross-mod view visibility. Magelight 0.9.1+ multicasts its UI-mode exit
//      callback, so we learn the ViewId of whichever mod released the mode, and
//      v4's GetViewInfo reports that view's current visibility. This is the only
//      signal that actually answers "is the page still drawn".
//   2. Game paused. Covers hosts that pause the world for the page.
//   3. A short debounce, so a single frame of input hand-off does not flash the
//      radar. A hard cap stops any of the above from hiding it forever.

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

    namespace detail {

        enum class Probe : std::uint8_t { Unknown, Ready, Disabled };

        // ── Magelight cross-mod view visibility ──────────────────────────────
        // Written from the game thread (exit callback, SKSE task), read from the
        // render thread.
        inline std::atomic<std::uint64_t> g_exitedView{ 0 };
        inline std::atomic<bool> g_exitedViewVisible{ false };
        inline std::atomic<bool> g_queryInFlight{ false };
        inline std::atomic<bool> g_queryRefused{ false };

        inline const MAGELIGHT_API::MagelightApi4* Api4();
        inline void ProbeExitedView(std::uint64_t a_view, bool a_announce);

        inline void OnUIModeExit(std::uint64_t a_view) {
            g_exitedView.store(a_view, std::memory_order_relaxed);
            g_exitedViewVisible.store(false, std::memory_order_relaxed);
            // Called on the game thread: a free place to ask once, and log the
            // answer, so a refusal is diagnosed instead of guessed at.
            ProbeExitedView(a_view, true);
        }

        inline const MAGELIGHT_API::MagelightApi4* Api4() {
            static const auto* api = []() -> const MAGELIGHT_API::MagelightApi4* {
                const auto* raw = reinterpret_cast<const MAGELIGHT_API::MagelightApi4*>(
                    MAGELIGHT_API::RequestApiRaw(MAGELIGHT_API::kApiVersion4));
                if (!raw) {
                    logger::info("[WebUI] Magelight v4 API unavailable; cross-mod view visibility off");
                    return nullptr;
                }
                // 0.9.1+ multicast: every registered plugin hears every exit,
                // with the ViewId of the view that released UI mode.
                if (raw->SetUIModeExitCallback) raw->SetUIModeExitCallback(&OnUIModeExit);
                return raw;
            }();
            return api;
        }

        inline void ProbeExitedView(std::uint64_t a_view, bool a_announce) {
            const auto* api = Api4();
            if (!api || !api->GetViewInfo) return;

            MAGELIGHT_API::ViewDesc desc{};
            desc.size = sizeof(MAGELIGHT_API::ViewDesc);
            const auto result = api->GetViewInfo(a_view, &desc);

            if (result == MAGELIGHT_API::Result::Ok) {
                g_exitedViewVisible.store(desc.startVisible, std::memory_order_relaxed);
                if (a_announce) {
                    logger::info("[WebUI] exit view={} name=\"{}\" visible={}", a_view,
                                 desc.name ? desc.name : "?", desc.startVisible);
                }
                return;
            }

            g_exitedViewVisible.store(false, std::memory_order_relaxed);
            if (!g_queryRefused.exchange(true)) {
                logger::info("[WebUI] GetViewInfo(view={}) -> result {}; other mods' views are not readable, "
                             "falling back to pause + debounce",
                             a_view, static_cast<std::int32_t>(result));
            }
        }

        // Refresh at most ten times a second, on the game thread: the host's view
        // bookkeeping is not documented as render-thread safe.
        inline bool ExitedViewStillVisible() {
            const auto view = g_exitedView.load(std::memory_order_relaxed);
            if (!view) return false;
            if (g_queryRefused.load(std::memory_order_relaxed)) return false;

            static auto lastQuery = std::chrono::steady_clock::now() - std::chrono::hours(1);
            const auto now = std::chrono::steady_clock::now();
            if (now - lastQuery > std::chrono::milliseconds(100) && !g_queryInFlight.exchange(true)) {
                lastQuery = now;
                auto* tasks = SKSE::GetTaskInterface();
                if (tasks) {
                    tasks->AddTask([]() {
                        ProbeExitedView(g_exitedView.load(std::memory_order_relaxed), false);
                        g_queryInFlight.store(false);
                    });
                } else {
                    g_queryInFlight.store(false);
                }
            }
            return g_exitedViewVisible.load(std::memory_order_relaxed);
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

        // Input handed back but the page may still be drawn: ask the host.
        const bool pageVisible = !signal && !paused && detail::ExitedViewStillVisible();
        const bool capped = (now - lastSignal) > kHardCap;

        const bool held = !capped && (signal || paused || pageVisible || (now - lastSignal) < kDebounce);

        if (held != latched) {
            latched = held;
            if (held) {
                logger::info("[WebUI] overlay gate closed (signal={} paused={} view={})", signal, paused,
                             pageVisible);
            } else {
                const auto heldFor =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSignal).count();
                logger::info("[WebUI] overlay gate released after {} ms of no signal", heldFor);
                detail::g_exitedView.store(0, std::memory_order_relaxed);
            }
        }
        return held;
    }
}
