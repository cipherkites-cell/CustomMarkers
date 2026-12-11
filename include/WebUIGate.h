#pragma once
// Optional compatibility: keep this mod's HUD overlays off a web UI page.
//
// Prisma UI and Magelight UI draw their pages straight into the game's swapchain
// with their own Present hook, so anything this mod draws can land on top of
// them. Neither host is a dependency: both APIs are resolved at runtime through
// the factories they export, and a missing DLL simply reports "no page".
//
// Why this does not simply ask the hosts:
//  - Neither publishes "a page is on screen". They publish input focus, and a
//    page hands focus back between interactions while its pixels stay up.
//    Skygwent is the worked example: uiMode drops for a few seconds between
//    hands, the world never pauses, and the parchment stays on screen.
//  - Magelight does publish each view's box (anchor + x/y/w/h), its visibility
//    and the display size, for views it does not own (verified in game). That is
//    enough to answer the question that actually matters here: does any visible
//    view cover the radar? So this gate uses geometry, not a timer and not a
//    guess about intent.
//  - GoldenSeptim's dice panel is the case that made this necessary: it is a
//    click-through HUD view, 440x1000 at the top right, shown for a whole match.
//    "Is an interactive page up?" answers no between hands; "is the radar
//    covered?" answers yes, every time.
//  - A fullscreen view is the one place the box tells nothing: the announcer and
//    the purse are fullscreen and draw a single banner in a corner. There the
//    click-through flag is the only honest signal, so a fullscreen view counts
//    as covering only when it is interactive.
//  - Prisma exposes no geometry at all, so it keeps the focus signal alone.

#include <Windows.h>
#include <winver.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include <RE/Skyrim.h>
#include <SKSE/API.h>

#include "GlanceBounds.h"
#include "MagelightUI_API.h"
#include "PrismaUI_API.h"

#if defined(_MSC_VER)
    #pragma comment(lib, "version.lib")
#endif

namespace WebUIGate {

    // ViewIds observed in game are small sequential integers (21, 22, ...).
    // GetViewInfo answers InvalidView for ids that do not exist, so a bounded
    // scan is safe and cheap.
    inline constexpr std::uint64_t kProbeMaxId = 96;

    // A view must not merely touch the radar edge to count: this absorbs the
    // soft shadow and the page's own transparent margin.
    inline constexpr float kCoverMargin = 0.01f;

    namespace detail {

        enum class Probe : std::uint8_t { Unknown, Ready, Disabled };

        // Game thread writes, render thread reads.
        inline std::atomic<bool> g_covered{ false };
        inline std::atomic<bool> g_scanInFlight{ false };
        inline std::atomic<std::uint64_t> g_coverId{ 0 };

        inline const MAGELIGHT_API::MagelightApi4* Api4() {
            static const auto* api = []() -> const MAGELIGHT_API::MagelightApi4* {
                const auto* raw = reinterpret_cast<const MAGELIGHT_API::MagelightApi4*>(
                    MAGELIGHT_API::RequestApiRaw(MAGELIGHT_API::kApiVersion4));
                if (!raw || !raw->GetViewInfo || !raw->GetDisplaySize) {
                    logger::info("[WebUI] Magelight v4 view query unavailable; coverage test off");
                    return nullptr;
                }
                return raw;
            }();
            return api;
        }

        // True when the view's box, in normalised screen space, overlaps the
        // radar's box widened by kCoverMargin.
        inline bool CoversRadar(const MAGELIGHT_API::ViewDesc& a_desc, int a_w, int a_h) {
            // A fullscreen view reports the whole backbuffer whether or not its
            // page fills it: the announcer and the purse are fullscreen and draw
            // one banner in a corner. clickThrough is what separates those from
            // a page that really takes the screen, so trust it only here.
            if (a_desc.fullscreen) return !a_desc.clickThrough;

            const int rx0 = GlanceBounds::radarX0.load(std::memory_order_relaxed);
            const int ry0 = GlanceBounds::radarY0.load(std::memory_order_relaxed);
            const int rx1 = GlanceBounds::radarX1.load(std::memory_order_relaxed);
            const int ry1 = GlanceBounds::radarY1.load(std::memory_order_relaxed);
            const int fw = GlanceBounds::frameW.load(std::memory_order_relaxed);
            const int fh = GlanceBounds::frameH.load(std::memory_order_relaxed);
            if (rx1 <= rx0 || ry1 <= ry0 || fw <= 0 || fh <= 0 || a_w <= 0 || a_h <= 0) {
                // The radar has not been drawn yet: nothing to compare against.
                return false;
            }

            const float w = static_cast<float>(a_desc.w);
            const float h = static_cast<float>(a_desc.h);
            const float x = static_cast<float>(a_desc.x);
            const float y = static_cast<float>(a_desc.y);

            float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
            switch (a_desc.anchor) {
                case MAGELIGHT_API::Anchor::TopLeft:
                    x0 = x;         y0 = y;         x1 = x + w;     y1 = y + h;
                    break;
                case MAGELIGHT_API::Anchor::TopRight:
                    x1 = static_cast<float>(a_w) - x;   x0 = x1 - w;    y0 = y;         y1 = y + h;
                    break;
                case MAGELIGHT_API::Anchor::BottomLeft:
                    x0 = x;         y1 = static_cast<float>(a_h) - y;   y0 = y1 - h;    x1 = x + w;
                    break;
                default:   // BottomRight
                    x1 = static_cast<float>(a_w) - x;   x0 = x1 - w;    y1 = static_cast<float>(a_h) - y;   y0 = y1 - h;
                    break;
            }
            const float invW = 1.0f / static_cast<float>(a_w);
            const float invH = 1.0f / static_cast<float>(a_h);
            x0 *= invW; x1 *= invW; y0 *= invH; y1 *= invH;

            const float nx0 = static_cast<float>(rx0) / static_cast<float>(fw) - kCoverMargin;
            const float ny0 = static_cast<float>(ry0) / static_cast<float>(fh) - kCoverMargin;
            const float nx1 = static_cast<float>(rx1) / static_cast<float>(fw) + kCoverMargin;
            const float ny1 = static_cast<float>(ry1) / static_cast<float>(fh) + kCoverMargin;

            return x0 < nx1 && x1 > nx0 && y0 < ny1 && y1 > ny0;
        }

        // Walks the id range and records whether a visible view covers the radar.
        // a_dump lists every live view once, as the diagnostic for "what was on
        // screen during the gap".
        inline void ScanViews(bool a_dump) {
            const auto* api = Api4();
            if (!api) return;

            std::int32_t w = 0, h = 0;
            api->GetDisplaySize(&w, &h);

            bool covered = false;
            std::uint64_t coverId = 0;
            const char* coverName = nullptr;

            for (std::uint64_t id = 1; id <= kProbeMaxId; ++id) {
                MAGELIGHT_API::ViewDesc desc{};
                desc.size = sizeof(MAGELIGHT_API::ViewDesc);
                if (api->GetViewInfo(id, &desc) != MAGELIGHT_API::Result::Ok) continue;

                const bool covers = desc.startVisible && CoversRadar(desc, w, h);
                if (covers && !covered) {
                    coverId = id;
                    coverName = desc.name;
                }
                covered = covered || covers;

                if (a_dump) {
                    logger::info("[WebUI] view {} \"{}\" visible={} clickThrough={} layer={} box={},{} {}x{} coversRadar={}", id,
                                 desc.name ? desc.name : "?", desc.startVisible, desc.clickThrough,
                                 static_cast<std::int32_t>(desc.layer), desc.x, desc.y, desc.w, desc.h, covers);
                }
            }

            static bool wasCovered = false;
            if (covered != wasCovered) {
                wasCovered = covered;
                if (covered) {
                    logger::info("[WebUI] radar covered by view {} \"{}\"", coverId, coverName ? coverName : "?");
                } else {
                    logger::info("[WebUI] no view covers the radar");
                }
            }

            g_covered.store(covered, std::memory_order_relaxed);
            g_coverId.store(coverId, std::memory_order_relaxed);
        }

        // Refreshes off the render thread: the host's view bookkeeping is not
        // documented as render-thread safe. Forced scans (page opened or closed)
        // bypass the interval, since that is exactly the moment the answer
        // changes.
        inline void RequestScan(bool a_force) {
            static auto lastScan = std::chrono::steady_clock::now() - std::chrono::hours(1);
            const auto now = std::chrono::steady_clock::now();
            const bool due = a_force || (now - lastScan) >= std::chrono::milliseconds(250);
            if (!due || g_scanInFlight.exchange(true)) return;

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

        inline bool PrismaPageOpen() {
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

        inline bool MagelightFocused() {
            static Probe state = Probe::Unknown;
            static const MAGELIGHT_API::MagelightApi1* api = nullptr;

            if (state == Probe::Unknown) {
                api = MAGELIGHT_API::RequestApi(MAGELIGHT_API::kApiVersion1);
                if (api && api->IsUIModeActive) {
                    logger::info("[WebUI] Magelight UI {} detected; overlays hide while a page holds UI mode",
                                 api->hostVersion ? api->hostVersion : "?");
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
    }

    // True while a web UI page is up: it either holds input focus, or a view it
    // owns is drawn over the radar. Nothing here is time-based.
    inline bool IsPageOpen() {
        static bool wasFocused = false;

        const bool focused = detail::PrismaPageOpen() || detail::MagelightFocused();
        // A page opening or closing is when the answer changes: re-read the
        // views right away instead of waiting for the interval.
        detail::RequestScan(focused || wasFocused);
        wasFocused = focused;

        const bool covered = detail::g_covered.load(std::memory_order_relaxed);

        // Diagnostics only: a permanent cover would hide the radar for good, so
        // say so once, with the view's id, instead of failing silently.
        static auto coveredSince = std::chrono::steady_clock::now();
        static bool warned = false;
        if (covered && !focused) {
            if (!warned && std::chrono::steady_clock::now() - coveredSince > std::chrono::seconds(60)) {
                warned = true;
                logger::warn("[WebUI] view {} has covered the radar for 60 s; the radar stays hidden while it is visible",
                             detail::g_coverId.load(std::memory_order_relaxed));
            }
        } else {
            coveredSince = std::chrono::steady_clock::now();
            warned = false;
        }

        return focused || covered;
    }
}