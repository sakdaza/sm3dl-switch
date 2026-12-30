#include "sm3dl_cheats_entry.h"

#include "sm3dl_cheats.h"
#include "sm3dl_graphics_defaults.h"

#if defined(__SWITCH__)
#include "fast/backends/gfx_deko3d.h"
#include "fast/sm3dl/graphics_settings_persistence.h"
#include "sm3dl_switch_loading_screen.h"
#include "sm3dl_title_grass_rules.h"
#endif

#include <algorithm>

namespace Sm3dlSwitch {

namespace detail {

Sm3dlCheatsRuntimeState& CheatsState() noexcept {
    static Sm3dlCheatsRuntimeState state{};
    return state;
}

} // namespace detail

bool IsSm3dlGameplayHapticsSuppressed() noexcept {
    return detail::CheatsState().Engine.IsGameplayHapticsSuppressed();
}

void Sm3dlInstallGraphicsDefaultsOutOfLine() {
#if defined(__SWITCH__)
    if (Sm3dlMigrateGraphicsDefaultsInDir("sdmc:/switch/sm3dl/config")) {
        Sm3dlNativeGame::InvalidateSwitchBootConfigDirIndex();
        Fast::Deko3d::InvalidateConfigDirIndex();
    }
    Fast::Sm3dl::InstallTitleGrassRuleDefaults(Sm3dlNativeGame::Sm3dlTitleGrassRuleDefaults());
#endif
}

StarboardCtr::TitleCheatsProvider MakeSm3dlCheatsProvider() noexcept {
    StarboardCtr::TitleCheatsProvider provider{};
    provider.Rows = kSm3dlCheatRows;
    provider.OnSettingChanged = [](std::string_view key, int valueIndex) noexcept {
        auto& cfg = detail::CheatsState().Config;
        if (key == "always_show_coins") {
            cfg.AlwaysShowCoins = (valueIndex == 1);
        } else if (key == "analog_movement") {
            cfg.AnalogMovement = (valueIndex == 1);
        } else if (key == "cheat_inf_lives") {
            cfg.InfiniteLives = (valueIndex == 1);
        } else if (key == "cheat_freeze_timer") {
            cfg.FreezeTimer = (valueIndex >= 1);
            cfg.HideTimer = (valueIndex == 2);
        } else if (key == "cheat_reserve_item") {
            cfg.ReserveItem = static_cast<uint8_t>(
                std::clamp(valueIndex, 0, static_cast<int>(Sm3dlCheats::kMaxReserveItem)));
        } else if (key == "cheat_invincible") {
            cfg.Invincible = (valueIndex == 1);
        } else if (key == "cheat_max_lives") {
            cfg.MaxLives1110 = (valueIndex == 1);
        } else if (key == "cheat_moon_jump") {
            cfg.MoonJump = static_cast<uint8_t>(std::clamp(valueIndex, 0, 2));
        } else if (key == "cheat_high_jump") {
            cfg.HighJump = static_cast<uint8_t>(std::clamp(valueIndex, 0, 3));
        } else if (key == "cheat_low_gravity") {
            cfg.LowGravity = static_cast<uint8_t>(std::clamp(valueIndex, 0, 2));
        } else if (key == "cheat_hover_glide") {
            cfg.HoverGlide = (valueIndex == 1);
        } else if (key == "cheat_speed_boost") {
            cfg.SpeedBoost = static_cast<uint8_t>(std::clamp(valueIndex, 0, 3));
        } else if (key == "cheat_walk_walls") {
            cfg.WalkThroughWalls = (valueIndex == 1);
        } else if (key == "cheat_force_figure") {
            cfg.ForceFigure = static_cast<uint8_t>(std::clamp(valueIndex, 0, 6));
        }
    };
    provider.ShouldUpdate = []() noexcept -> bool {
        const auto& st = detail::CheatsState();
        return !st.Engine.GetStats().SignatureChecked ||
               st.Config.AnyEnabled() || st.Engine.HasActiveGameplayHooks() ||
               st.Engine.HasActiveCutscene() || st.Engine.HasPendingStagePoll();
    };
    provider.ResetIdleState = []() noexcept {
        detail::CheatsState().Engine.NoteIdleTick();
    };
    provider.NoteStateRestored = []() noexcept {
        detail::CheatsState().Engine.NoteStateRestored();
    };
    provider.Update = [](const StarboardCtr::TitleCheatMemory& memory) noexcept {
        auto& st = detail::CheatsState();
        auto mem = memory;
        st.Engine.Update(mem, st.Config);
    };
    provider.HandlesPc = [](uint32_t pc) noexcept -> bool {
        return detail::CheatsState().Engine.HandlesPc(pc);
    };
    provider.ExecuteHook = [](uint32_t pc, StarboardCtr::TitleCheatGuestState& state,
                              const StarboardCtr::TitleCheatMemory& memory,
                              uint32_t* nextPc) noexcept -> bool {
        auto mem = memory;
        return detail::CheatsState().Engine.ExecuteHook(pc, state, mem, nextPc);
    };
    provider.IsCourseTimerHidden = []() noexcept -> bool {
        return detail::CheatsState().Config.HideTimer;
    };
    provider.RepeatStarMedalEvent = []() noexcept -> uint64_t {
        return detail::CheatsState().Engine.RepeatStarMedalEvent();
    };
    provider.CurrentStageName = []() noexcept -> const char* {
        return detail::CheatsState().Engine.CurrentStageName();
    };
    return provider;
}

StarboardCtr::CutsceneSkipProvider MakeSm3dlCutsceneSkipProvider() noexcept {
    StarboardCtr::CutsceneSkipProvider provider{};
    provider.QueryStatus = [](void*) noexcept -> StarboardCtr::CutsceneSkipStatus {
        return detail::CheatsState().Engine.QueryCutsceneSkipStatus();
    };
    provider.TriggerSkip = [](void*) noexcept -> bool {
        return detail::CheatsState().Engine.TriggerCutsceneSkip();
    };
    provider.ConsumePlusWhileActive = true;
    provider.HiddenUntilPressed = true;
    provider.AccentRgba32 = StarboardCtr::kCutsceneSkipAccentWarmGold;
    return provider;
}

} // namespace Sm3dlSwitch
