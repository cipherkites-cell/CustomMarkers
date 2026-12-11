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
// The signal each host gives is the one that means "the player is inside a
// page", not "the host has a view":
//   - Prisma UI: HasAnyActiveFocus(). A page that took input has focus; a
//     permanent HUD view (never focused) does not, and must not hide the radar.
//   - Magelight UI: IsUIModeActive(), the host's cross-surface mutex, held by
//     the page the player is interacting with. A click-through HUD view never
//     takes it.

#include <Windows.h>
#include <winver.h>
#include <cstddef>
#include <cstdint>

#include "MagelightUI_API.h"
#include "PrismaUI_API.h"

#if defined(_MSC_VER)
    #pragma comment(lib, "version.lib")
#endif

namespace WebUIGate {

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

            return state == Probe::Ready && api->HasAnyActiveFocus();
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

            return state == Probe::Ready && api->IsUIModeActive();
        }
    }

    // True while a Prisma UI or Magelight UI page is open and taking input.
    inline bool IsPageOpen() {
        return detail::PrismaUIPageOpen() || detail::MagelightPageOpen();
    }
}