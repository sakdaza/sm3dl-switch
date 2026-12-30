// Two-player 3D World-style couch co-op declarations for Super Mario 3D Land.
// Implementation lives out-of-line in sm3dl_coop_runtime.cpp so edits to co-op
// hooks/probe/build tables only recompile one small TU (~3s vs ~11s).
#pragma once

#include "sm3dl_coop_entry.h"
#include "sm3dl_coop_hooks.h"
#include "sm3dl_coop_input.h"
#include "starboard_title_hooks.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Sm3dlSwitch {

inline constexpr std::array<StarboardCtr::TitleCheatOption, 2> kSm3dlCoopP2DamageOptions{{
    {"Normal", std::nullopt},
    {"No damage", std::string_view("1")},
}};

inline constexpr std::array<StarboardCtr::TitleCheatRowSpec, 2> kSm3dlCoopRows{{
    {"coop_enabled", "coop_enabled", "SM3DL_COOP", "Two-player co-op (Experimental)",
     "Mario & Luigi couch co-op (press L+R or SL+SR on controller 2)",
     {}, "Controls"},
    {"coop_p2_damage", "coop_p2_damage", "SM3DL_COOP_P2_NO_DAMAGE", "Player 2 damage",
     "Assist option: No damage protects Player 2 from enemy hits", kSm3dlCoopP2DamageOptions, "Controls"},
}};

// Lightweight lock-free HUD status flags read by IsCoopOverlayVisible() and
// HandleCoopOverlayInput() every host frame without acquiring HudLock or
// copying/interpolating 3D world vectors.
struct Sm3dlCoopHudFastFlags {
    bool Enabled = false;
    bool InCourse = false;
    bool HudInPlay = false;
    bool CamValid = false;
    bool InPause = false;
    bool InMap = false;
    bool Port1Joined = false;
    bool Port1Connected = false;
    bool SitsOut = false;
    bool P2Luigi = true;
    bool HasBubble = false;
    bool SameChar = false;
    bool NearOffscreenRisk = false;
    uint16_t PopBurstSeq16 = 0U;
};

[[nodiscard]] inline Sm3dlCoopHudFastFlags Sm3dlCoopFastFlagsFromSnapshot(
    const sm3dl::coop::CoopHudSnapshot& snap) noexcept {
    Sm3dlCoopHudFastFlags out{};
    out.Enabled = snap.Enabled;
    out.InCourse = snap.InCourse;
    out.HudInPlay = snap.HudInPlay;
    out.CamValid = snap.CamValid;
    out.InPause = snap.InPause;
    out.InMap = snap.InMap;
    out.Port1Joined = snap.Port1Joined;
    out.Port1Connected = snap.Port1Connected;
    out.SitsOut = snap.SitsOut;
    out.P2Luigi = snap.P2Luigi;
    out.HasBubble = (snap.BubbledPlayer != 0U);
    out.SameChar = (snap.P1Luigi == snap.P2Luigi);
    // Offscreen medallions only trigger when both players are active unbubbled and
    // >= 400u apart; wake up 60u early (340u) or conservatively if positions are invalid.
    if (snap.BubbledPlayer == 0U && snap.State == sm3dl::coop::P2State::Active) {
        if (!snap.P1PosValid || !snap.P2PosValid) {
            out.NearOffscreenRisk = true;
        } else {
            const auto d = snap.P1Pos - snap.P2Pos;
            const float distSq = d.x * d.x + d.y * d.y + d.z * d.z;
            out.NearOffscreenRisk = (distSq >= 340.0F * 340.0F);
        }
    }
    out.PopBurstSeq16 = static_cast<uint16_t>(snap.PopBurstSeq & 0xFFFFU);
    return out;
}

[[nodiscard]] Sm3dlCoopHudFastFlags Sm3dlCoopReadHudFastFlags() noexcept;

// Thread-safe HUD snapshot read by the host 3D World overlay every frame.
// When 60 FPS visual interpolation is active (`visualAlpha` in 0..1), smoothly
// blends camera and 3D actor/bubble positions between the previous and current
// logical steps so 3D-projected overlay elements stay locked to 3D rendering.
[[nodiscard]] sm3dl::coop::CoopHudSnapshot Sm3dlCoopReadHudSnapshot(
    float visualAlpha = 1.0F) noexcept;

// Called on the game thread each time PresentVisualFrame commits a completed
// guest visual frame into the presentation pipeline so delayed-pipeline 60 Hz
// bubble/camera overlay interpolation stays locked 1:1 with the presented 3D scene.
void Sm3dlCoopOnVisualFrameCommitted(bool delayedPipeline) noexcept;

[[nodiscard]] bool Sm3dlCoopHandlesPc(uint32_t pc) noexcept;

bool Sm3dlCoopExecuteHook(uint32_t pc, StarboardCtr::TitleCheatGuestState& state,
                          const StarboardCtr::TitleCheatMemory& memory,
                          uint32_t* nextPc) noexcept;

[[nodiscard]] bool Sm3dlCoopWantsUpdate() noexcept;

void Sm3dlCoopUpdate(const StarboardCtr::TitleCheatMemory& memory) noexcept;

void Sm3dlCoopNoteStateRestored() noexcept;

size_t Sm3dlCoopSaveStateBlob(uint8_t* out, size_t capacity) noexcept;

void Sm3dlCoopNoteStateRestoredWithBlob(const uint8_t* data, size_t size) noexcept;

bool Sm3dlCoopOnSettingChanged(std::string_view key, int valueIndex) noexcept;

void Sm3dlCoopSetPort1Source(sm3dl::coop::CoopHooks::Port1Source source,
                             void* context) noexcept;

[[nodiscard]] const sm3dl::coop::HookStats& Sm3dlCoopStats() noexcept;

[[nodiscard]] sm3dl::coop::P2State Sm3dlCoopPlayer2State() noexcept;

} // namespace Sm3dlSwitch
