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
// Both hosts expose an *input* signal, not a visibility one:
//   - Prisma UI: HasAnyActiveFocus(). Views are handled per id, and only the mod
//     that created a view knows its id, so a third party cannot ask "is this one
//     on screen".
//   - Magelight UI: IsUIModeActive()/GetUIModeOwner(). Same shape: v4 can
//     enumerate its own views, and its events go to the owning mod only.
// So a page that animates (dealing cards, a scripted transition) releases the
// signal while its pixels stay on screen. Rather than guess a duration, the gate
// treats "the game is paused" as the page still being up: the host pauses the
// world for the page, and an animation inside that page does not unpause it. The
// short kDebounce exists only to absorb a single frame of input hand-off noise.

#include <Windows.h>
#include <winver.h>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include <RE/Skyrim.h>

#include "MagelightUI_API.h"
#include "PrismaUI_API.h"

#if defined(_MSC_VER)
    #pragma comment(lib, "version.lib")
#endif

namespace WebUIGate {

    // Absorbs one frame of input hand-off noise between the host and the game.
    // This is not the mechanism that keeps the gate shut during an animation.
    inline constexpr auto kDebounce = std::chrono::milliseconds(200);

    namespace detail {

        enum class Probe : std::uint8_t { Unknown, Ready, Disabled };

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

        // The host pauses the world for a page (Magelight EnterUIModeEx's
        // pauseGame, Prisma Focus's pauseGame), and an animation inside the page
        // does not lift that pause. This is what keeps the gate shut while the
        // page is on screen but has handed input back for a moment.
        inline bool GamePaused() {
            auto* ui = RE::UI::GetSingleton();
            return ui && ui->GameIsPaused();
        }
    }

    // True while a Prisma UI / Magelight UI page is up: while either host reports
    // input, while the game is paused for it, plus one debounce frame.
    inline bool IsPageOpen() {
        static auto lastSignal = std::chrono::steady_clock::now() - std::chrono::hours(1);
        static bool latched = false;

        const auto now = std::chrono::steady_clock::now();
        const bool signal = detail::PrismaUIPageOpen() || detail::MagelightPageOpen();
        const bool paused = detail::GamePaused();
        if (signal) lastSignal = now;

        const bool held = signal || paused || (now - lastSignal) < kDebounce;
        if (held != latched) {
            latched = held;
            if (held) {
                logger::info("[WebUI] overlay gate closed (signal={} paused={})", signal, paused);
            } else {
                const auto heldFor =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSignal).count();
                logger::info("[WebUI] overlay gate released after {} ms of no signal", heldFor);
            }
        }
        return held;
    }
}
