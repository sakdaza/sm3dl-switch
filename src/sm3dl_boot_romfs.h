#pragma once

// RAM-tiered virtual RomFS boot preload + non-blocking background warm planner
// for Super Mario 3D Land.
//
// Two-phase zero-regression boot architecture:
//   Phase 1 (synchronous mount-time, overlapped on romFsSetupThread):
//     BuildSm3dlBootVirtualRomFsFiles caps mount-time payload reads at <= 24 MiB
//     (16 MiB Applet / 24 MiB Lean, Medium, Full: the exact proven 222-file
//     ~22.67 MiB set covering RedPepperSound.bcsar, SystemData, EffectData,
//     LocalizedData, LayoutData, TitleStage, World Map stage defs, Mario base/
//     powerups/animations, and boot/menu/course-in jingles), read sequentially
//     in one ascending-offset sweep while renderer, shaders, and audio init run
//     in parallel.
//   Phase 2 (non-blocking background warm via PlanBootRomFsWarmRanges):
//     Pure metadata-only planning (zero payload reads on the boot critical path)
//     for Medium (48 MiB total -> +24 MiB async) and Full (128 MiB total ->
//     +104 MiB async) Switch sessions. Emits priority Stage 3 ranges first
//     (Co-op Luigi models, Mini/Koopa animations, all 418 StageData/*.szs,
//     60/60 5-Castle / Bowser KoopaSecondStage objects, Thwomp/bosses/core
//     enemies/blocks/items, and 7 short goal/castle jingles) followed by Stage 4
//     (all remaining non-stream ObjectData/SystemData/EffectData archives, so
//     100% of all 1,683 non-stream archives plus 13 short streams ~125.2 MiB
//     reside in RAM with zero duplication while large looping BGM .bcstm tracks
//     remain streamed). CtrRomFsWarmWorker streams these ranges in preemptible
//     128 KiB chunks into the shared CtrRomFsBlockCache during Title/FileSelect.
//
// Budget tiers scale automatically with effective Switch heap capacity via
// Fast::Deko3d::MemoryPolicy::EffectiveRamBytes so constrained Album applet
// sessions (~380-440 MiB heap) and 1.5 GiB emulator heaps never OOM.
//
// Pre-override savestates remain 100% compatible across all RAM tiers because
// every preloaded file preserves its exact unmodified base RomFS VirtualSize
// and StaticData payload, and user mods in sdmc:/switch/sm3dl/mods always take
// higher priority than virtual RomFS files in CtrLayeredRomFs.

#include "fast/backends/gfx_deko3d_memory_policy.h"
#include "starboard_title_hooks.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace Sm3dlSwitch {

// RAM thresholds mirroring Fast::Deko3d::MemoryPolicy tiers.
inline constexpr uint64_t kSm3dlPreloadAppletRamThresholdBytes = 768ULL << 20;
inline constexpr uint64_t kSm3dlPreloadMediumRamThresholdBytes = 1408ULL << 20;
inline constexpr uint64_t kSm3dlPreloadFullRamThresholdBytes =
    Fast::Deko3d::MemoryPolicy::kFullRamBytes;

// Per-tier RomFS RAM preload caps:
//   - Applet (<768 MiB non-zero):  16 MiB (RedPepperSound.bcsar + core System/Effect/
//                                          Shader/TitleStage/Mario/Core Layouts/Localized;
//                                          100% OOM-safe in 380-440 MiB applet heap)
//   - Lean (768..1407 MiB / 0):    24 MiB (exact proven 22.67 MiB boot/title/layout/
//                                          localized/BCSAR/WorldMap/Mario/jingle set)
//   - Medium (1408..2559 MiB):     48 MiB (+ all Luigi co-op models, Mini/Koopa anims,
//                                          all 418 StageData/*.szs, 60/60 KoopaSecondStage
//                                          objects, bosses, core enemies/blocks/items,
//                                          and early stages; safe on 1.5 GiB heaps)
//   - Full (>=2560 MiB):          128 MiB (ALL 1,683 non-stream RomFS archives across
//                                          ObjectData/StageData/LayoutData/LocalizedData/
//                                          EffectData/SystemData/SoundData + 13 short
//                                          boot/jingle/goal/castle streams; ~125.2 MiB
//                                          total with ~2.8 MiB CJK font headroom; large
//                                          looping BGM .bcstm tracks remain streamed)
inline constexpr uint64_t kSm3dlRomFsPreloadBudgetAppletBytes = 16ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlRomFsPreloadBudgetLeanBytes   = 24ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlRomFsPreloadBudgetMediumBytes = 48ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlRomFsPreloadBudgetFullBytes   = 128ULL * 1024ULL * 1024ULL;

// Synchronous mount-time preload cap (<= 24 MiB) so cold boot stays fast while
// remaining Medium (48 MiB) / Full (128 MiB) RomFS archives warm asynchronously
// via TitleHooks::PlanBootRomFsWarmRanges.
inline constexpr uint64_t kSm3dlRomFsSyncBootPreloadCapBytes  = kSm3dlRomFsPreloadBudgetLeanBytes;

// Single-file safety caps and legacy Lean cap alias.
inline constexpr uint64_t kSm3dlBootPreloadMaxFileBytes          = 2ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlBootPreloadMaxFontArchiveBytes   = 4ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlBootPreloadMaxSoundArchiveBytes  = 16ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kSm3dlBootPreloadMaxLocalizedFileBytes = 512ULL * 1024ULL;
inline constexpr uint64_t kSm3dlBootPreloadMaxLayoutFileBytes    = 256ULL * 1024ULL;
inline constexpr uint64_t kSm3dlBootPreloadMaxTotalBytes         = kSm3dlRomFsPreloadBudgetLeanBytes;

[[nodiscard]] constexpr uint64_t SelectSm3dlRomFsPreloadBudgetBytes(
    uint64_t processTotalBytes, uint64_t heapCapacityBytes) noexcept {
    const uint64_t effective =
        Fast::Deko3d::MemoryPolicy::EffectiveRamBytes(processTotalBytes, heapCapacityBytes);
    if (effective >= kSm3dlPreloadFullRamThresholdBytes) {
        return kSm3dlRomFsPreloadBudgetFullBytes;
    }
    if (effective >= kSm3dlPreloadMediumRamThresholdBytes) {
        return kSm3dlRomFsPreloadBudgetMediumBytes;
    }
    if (effective != 0U && effective < kSm3dlPreloadAppletRamThresholdBytes) {
        return kSm3dlRomFsPreloadBudgetAppletBytes;
    }
    return kSm3dlRomFsPreloadBudgetLeanBytes;
}

[[nodiscard]] constexpr uint64_t SelectSm3dlSyncBootPreloadBudgetBytes(
    uint64_t processTotalBytes, uint64_t heapCapacityBytes) noexcept {
    const uint64_t total =
        SelectSm3dlRomFsPreloadBudgetBytes(processTotalBytes, heapCapacityBytes);
    return total < kSm3dlRomFsSyncBootPreloadCapBytes
               ? total
               : kSm3dlRomFsSyncBootPreloadCapBytes;
}

[[nodiscard]] inline uint64_t QuerySm3dlRomFsPreloadBudgetBytes() noexcept {
#if defined(__SWITCH__)
    return SelectSm3dlRomFsPreloadBudgetBytes(
        Fast::Deko3d::MemoryPolicy::QueryProcessTotalBytes(),
        Fast::Deko3d::MemoryPolicy::QueryHeapCapacityBytes());
#else
    return SelectSm3dlRomFsPreloadBudgetBytes(0U, 0U);
#endif
}

[[nodiscard]] inline uint64_t QuerySm3dlSyncBootPreloadBudgetBytes() noexcept {
#if defined(__SWITCH__)
    return SelectSm3dlSyncBootPreloadBudgetBytes(
        Fast::Deko3d::MemoryPolicy::QueryProcessTotalBytes(),
        Fast::Deko3d::MemoryPolicy::QueryHeapCapacityBytes());
#else
    return SelectSm3dlSyncBootPreloadBudgetBytes(0U, 0U);
#endif
}

// Stage 1a: Boot-critical engine, sound/light/shader tables, TitleStage scene,
// core Mario + Tanooki models, and Title/FileSelect layouts (~0.99 MiB).
// Combined with SoundData/RedPepperSound.bcsar (14.42 MiB), this totals 15.41 MiB
// and fits 100% inside the 16 MiB constrained Applet Mode cap alongside core
// LocalizedData fonts/messages.
inline constexpr std::array<std::string_view, 32U> kSm3dlAppletCoreRomFsPaths{{
    // Core engine, sound, lighting & shader tables (frames 1..10).
    "SystemData/CreatorClassNameTable.szs",
    "SystemData/primitive_renderer_ctr.bsm",
    "EffectData/EffectData.szs",
    "LocalizedData/Common/ProjectData.szs",
    "ObjectData/GameSystemDataTable.szs",
    "ObjectData/ResourceSystem.szs",
    "ObjectData/LightDataArea.szs",
    "ObjectData/LightDataMap.szs",
    "ObjectData/Shader.szs",
    "SoundData/AudioEffectTable.szs",
    "SoundData/BgmTable.szs",
    "SoundData/SoundDataBase.szs",
    // TitleStage scene data & logo.
    "StageData/TitleStageMap1.szs",
    "StageData/TitleStageDesign1.szs",
    "LayoutData/TitleLogo.szs",
    // Mario base + TitleStage Tanooki costume models.
    "ObjectData/Mario.szs",
    "ObjectData/MarioHandL.szs",
    "ObjectData/MarioHandR.szs",
    "ObjectData/MarioSilhouette.szs",
    "ObjectData/MarioSilhouetteCounterStop.szs",
    "ObjectData/MarioRaccoonDog.szs",
    "ObjectData/MarioRaccoonDogSilhouette.szs",
    "ObjectData/MarioRaccoonDogTail.szs",
    "ObjectData/MarioRaccoonDogTailAnimation.szs",
    // Core boot/title/file-select layouts (remaining layouts discovered via /LayoutData/).
    "LayoutData/TitleStart.szs",
    "LayoutData/StreetPassBG.szs",
    "LayoutData/StreetPassBGD.szs",
    "LayoutData/FileSelect.szs",
    "LayoutData/FileInfo.szs",
    "LayoutData/ButtonBack.szs",
    "LayoutData/HeadCopy.szs",
    "LayoutData/HeadDelete.szs",
}};

// Stage 1b: TitleStage PreLoadFileList1 + StageData.byml actor archives (~0.98 MiB).
inline constexpr std::array<std::string_view, 38U> kSm3dlTitleActorRomFsPaths{{
    "ObjectData/UsefulStepWoodBlock1x1x1M.szs",
    "ObjectData/DemoObjectFlowerOrangeA.szs",
    "ObjectData/DemoObjectFlowerPinkA.szs",
    "ObjectData/DemoObjectFlowerBlueA.szs",
    "ObjectData/TitleFlag.szs",
    "ObjectData/PeraKuribo.szs",
    "ObjectData/PeraKuriboBreak.szs",
    "ObjectData/TitleFieldStepB.szs",
    "ObjectData/LiftKeyMove3x3.szs",
    "ObjectData/TitleField.szs",
    "ObjectData/EffectObjConfetti.szs",
    "ObjectData/BlockNote.szs",
    "ObjectData/BlockNoteWide.szs",
    "ObjectData/BlockBrick.szs",
    "ObjectData/BlockBrickBreak.szs",
    "ObjectData/BlockQuestion.szs",
    "ObjectData/BlockQuestionLong.szs",
    "ObjectData/BlockEmpty.szs",
    "ObjectData/Koura.szs",
    "ObjectData/RailDot.szs",
    "ObjectData/RailDotEnd.szs",
    "ObjectData/RailLine.szs",
    "ObjectData/ShadowVolumeBlock.szs",
    "ObjectData/ShadowVolumeCube.szs",
    "ObjectData/ShadowVolumeCylinder.szs",
    "ObjectData/ShadowVolumeDokan.szs",
    "ObjectData/ShadowVolumeSphere.szs",
    "ObjectData/TitleTrickRoom.szs",
    "ObjectData/PadData.szs",
    "ObjectData/Bird.szs",
    "ObjectData/Dokan.szs",
    "ObjectData/FootPrint.szs",
    "ObjectData/Kinopio.szs",
    "ObjectData/SkyLayerCloud.szs",
    "ObjectData/SuperLeaf.szs",
    "ObjectData/Coin.szs",
    "ObjectData/CoinCollect.szs",
    "ObjectData/CoinCollectEmpty.szs",
}};

// Stage 2a: Mario animations loaded during early TitleStage initialization (~2.47 MiB).
inline constexpr std::array<std::string_view, 2U> kSm3dlBootPreloadLargeRomFsPaths{{
    "ObjectData/MarioAnimation.szs",
    "ObjectData/MarioAnimationDemo.szs",
}};

// Stage 2b: Sound archive & boot/menu BGM streams (~15.39 MiB total; RedPepperSound.bcsar
// is prioritized in Stage 1a via /SoundData/ + explicit fallback so Applet Mode keeps it).
inline constexpr std::array<std::string_view, 3U> kSm3dlBootPreloadSoundArchivePaths{{
    "SoundData/RedPepperSound.bcsar",
    "SoundData/stream/StmDummy.bcstm",
    "SoundData/stream/STM_BGM_COURSE_SELECT.bcstm",
}};

// Stage 2c: Common World Map, Mario powerup, and gameplay transition/jingle archives
// (~1.30 MiB total). Together with Stage 1 + 2a + 2b this reproduces the exact
// 22.67 MiB Lean preload set under the 24 MiB cap.
inline constexpr std::array<std::string_view, 37U> kSm3dlBootPreloadCommonGameplayPaths{{
    // All 17 World Map stage definitions (~43 KiB total).
    "StageData/CourseSelectW1StageMap1.szs",
    "StageData/CourseSelectW2StageMap1.szs",
    "StageData/CourseSelectW3StageMap1.szs",
    "StageData/CourseSelectW4StageMap1.szs",
    "StageData/CourseSelectW5StageMap1.szs",
    "StageData/CourseSelectW6StageMap1.szs",
    "StageData/CourseSelectW7StageMap1.szs",
    "StageData/CourseSelectW8StageMap1.szs",
    "StageData/CourseSelectW9StageMap1.szs",
    "StageData/CourseSelectS1StageMap1.szs",
    "StageData/CourseSelectS2StageMap1.szs",
    "StageData/CourseSelectS3StageMap1.szs",
    "StageData/CourseSelectS4StageMap1.szs",
    "StageData/CourseSelectS5StageMap1.szs",
    "StageData/CourseSelectS6StageMap1.szs",
    "StageData/CourseSelectS7StageMap1.szs",
    "StageData/CourseSelectS8StageMap1.szs",
    // Universal Mario powerup costumes & goal flags (~570 KiB total).
    "ObjectData/MarioFire.szs",
    "ObjectData/MarioFireBall.szs",
    "ObjectData/MarioBoomerang.szs",
    "ObjectData/MarioBoomerangSilhouette.szs",
    "ObjectData/MarioMini.szs",
    "ObjectData/MarioMiniHandL.szs",
    "ObjectData/MarioMiniHandR.szs",
    "ObjectData/MarioMiniSilhouette.szs",
    "ObjectData/MarioMiniSilhouetteCounterStop.szs",
    "ObjectData/MarioRaccoonDogSpecial.szs",
    "ObjectData/MarioRaccoonDogStatue.szs",
    "ObjectData/MarioRaccoonDogStatueSilhouette.szs",
    "ObjectData/MarioRaccoonDogWhite.szs",
    "ObjectData/MarioRaccoonDogWhiteTail.szs",
    "ObjectData/MarioFlag.szs",
    "ObjectData/MarioFlagSuper.szs",
    // Universal course-in and mid-gameplay jingle streams (~719 KiB total).
    "SoundData/stream/STM_BGM_JG_COURSEIN.bcstm",
    "SoundData/stream/STM_BGM_HURRY_UP.bcstm",
    "SoundData/stream/STM_BGM_JG_MISS.bcstm",
    "SoundData/stream/STM_BGM_JG_GAME_OVER.bcstm",
}};

// Stage 3a (Medium 48 MiB+): Complete Luigi co-op character costume/silhouette set,
// Mini Mario animations, and Bowser demo animations (~3.68 MiB total).
// Eliminates microSD stalls on Co-op Luigi spawns, Small Mario transitions, and
// 5-Castle / 8-Castle Bowser sequences.
inline constexpr std::array<std::string_view, 23U> kSm3dlCoopAndAnimRomFsPaths{{
    "ObjectData/Luigi.szs",
    "ObjectData/LuigiFire.szs",
    "ObjectData/LuigiBoomerang.szs",
    "ObjectData/LuigiBoomerangSilhouette.szs",
    "ObjectData/LuigiMini.szs",
    "ObjectData/LuigiMiniSilhouette.szs",
    "ObjectData/LuigiMiniSilhouetteCounterStop.szs",
    "ObjectData/LuigiRaccoonDog.szs",
    "ObjectData/LuigiRaccoonDogSilhouette.szs",
    "ObjectData/LuigiRaccoonDogSpecial.szs",
    "ObjectData/LuigiRaccoonDogStatue.szs",
    "ObjectData/LuigiRaccoonDogStatueSilhouette.szs",
    "ObjectData/LuigiRaccoonDogTail.szs",
    "ObjectData/LuigiRaccoonDogWhite.szs",
    "ObjectData/LuigiRaccoonDogWhiteTail.szs",
    "ObjectData/LuigiSilhouette.szs",
    "ObjectData/LuigiSilhouetteCounterStop.szs",
    "ObjectData/MarioMiniAnimation.szs",
    "ObjectData/MarioMiniAnimationDemo.szs",
    "ObjectData/MarioAnimationDemoKoopa.szs",
    "ObjectData/MarioAnimationDemoKoopaLast.szs",
    "ObjectData/MarioMiniAnimationDemoKoopa.szs",
    "ObjectData/MarioMiniAnimationDemoKoopaLast.szs",
}};

// Stage 3c (Medium 48 MiB+): Priority ObjectData prefixes covering 60/60
// KoopaSecondStage (5-Castle/Bowser) objects, all bosses (Koopa, Bunbun, Punpun),
// Thwomp (Dossun), castle hazards, universal enemies/blocks/items/warps/lifts,
// and early stages (FirstStage, FieldWalkStage, ProperaBlockStage, DownHillStage).
inline constexpr std::array<std::string_view, 51U> kSm3dlHotObjectPrefixes{{
    "/ObjectData/Koopa",
    "/ObjectData/Dossun",
    "/ObjectData/Bunbun",
    "/ObjectData/Punpun",
    "/ObjectData/Lava",
    "/ObjectData/SkyLava",
    "/ObjectData/Needle",
    "/ObjectData/SwingNeedle",
    "/ObjectData/Bubble",
    "/ObjectData/EffectObjSpark",
    "/ObjectData/DemoObjectDemoCourseStartFortress",
    "/ObjectData/GeneratorEnemy",
    "/ObjectData/GhostPlayer",
    "/ObjectData/TransparentWall",
    "/ObjectData/ChainHead",
    "/ObjectData/WanwanChain",
    "/ObjectData/Kuribo",
    "/ObjectData/PataKuribo",
    "/ObjectData/Nokonoko",
    "/ObjectData/Packun",
    "/ObjectData/Karon",
    "/ObjectData/HammerBros",
    "/ObjectData/BoomerangBros",
    "/ObjectData/Kameck",
    "/ObjectData/Teresa",
    "/ObjectData/Killer",
    "/ObjectData/BombHei",
    "/ObjectData/Meragon",
    "/ObjectData/Block",
    "/ObjectData/Coin",
    "/ObjectData/Kinoko",
    "/ObjectData/FireBall",
    "/ObjectData/SuperStar",
    "/ObjectData/PoleGoal",
    "/ObjectData/RestartObj",
    "/ObjectData/Dokan",
    "/ObjectData/Warp",
    "/ObjectData/Lift",
    "/ObjectData/Trampoline",
    "/ObjectData/Telescope",
    "/ObjectData/TrampleSwitch",
    "/ObjectData/GyroLauncher",
    "/ObjectData/WoodBox",
    "/ObjectData/ChikuwaBlock",
    "/ObjectData/CoursePoint",
    "/ObjectData/CourseRoad",
    "/ObjectData/FirstStep",
    "/ObjectData/FieldWalk",
    "/ObjectData/Propera",
    "/ObjectData/DownHill",
    "/ObjectData/Fortress",
}};

// Stage 3d (Medium 48 MiB+ / Full 128 MiB): Short non-looping goal fanfares,
// Toad gift jingles, and castle-entry cue (~1.39 MiB total; large looping BGM
// .bcstm tracks stay streamed via the async read worker).
inline constexpr std::array<std::string_view, 7U> kSm3dlExtraJingleStreamPaths{{
    "SoundData/stream/STM_JG_KINO_GIFT_SILVER.bcstm",
    "SoundData/stream/STM_JG_KINO_GIFT_GOLD.bcstm",
    "SoundData/stream/STM_BGM_GOAL_01.bcstm",
    "SoundData/stream/STM_BGM_GOAL_02.bcstm",
    "SoundData/stream/STM_BGM_GOAL_03.bcstm",
    "SoundData/stream/STM_BGM_GOAL_03_B.bcstm",
    "SoundData/stream/STM_BGM_CASTLE_A.bcstm",
}};

namespace boot_romfs_detail {

[[nodiscard]] constexpr bool IsValidRomFsRelativePath(std::string_view path) noexcept {
    if (path.empty() || path.front() == '/' || path.back() == '/') {
        return false;
    }
    char prev = '\0';
    for (const char ch : path) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 0x20U || u > 0x7EU || ch == '\\') {
            return false;
        }
        if (prev == '.' && ch == '.') {
            return false;
        }
        if (prev == '/' && ch == '/') {
            return false;
        }
        prev = ch;
    }
    return true;
}

[[nodiscard]] constexpr bool IsValidObjectPrefix(std::string_view prefix) noexcept {
    if (prefix.size() <= 12U || !prefix.starts_with("/ObjectData/") || prefix.back() == '/') {
        return false;
    }
    return IsValidRomFsRelativePath(prefix.substr(1U));
}

template <size_t N>
[[nodiscard]] constexpr bool ValidatePathList(
    const std::array<std::string_view, N>& list) noexcept {
    for (size_t i = 0U; i < N; ++i) {
        if (!IsValidRomFsRelativePath(list[i])) {
            return false;
        }
        for (size_t j = i + 1U; j < N; ++j) {
            if (list[i] == list[j]) {
                return false;
            }
        }
    }
    return true;
}

template <size_t N1, size_t N2>
[[nodiscard]] constexpr bool ArePathListsDisjoint(
    const std::array<std::string_view, N1>& a,
    const std::array<std::string_view, N2>& b) noexcept {
    for (size_t i = 0U; i < N1; ++i) {
        for (size_t j = 0U; j < N2; ++j) {
            if (a[i] == b[j]) {
                return false;
            }
        }
    }
    return true;
}

template <size_t N>
[[nodiscard]] constexpr bool ValidateObjectPrefixList(
    const std::array<std::string_view, N>& list) noexcept {
    for (size_t i = 0U; i < N; ++i) {
        if (!IsValidObjectPrefix(list[i])) {
            return false;
        }
        for (size_t j = i + 1U; j < N; ++j) {
            if (list[i] == list[j] || list[i].starts_with(list[j]) ||
                list[j].starts_with(list[i])) {
                return false;
            }
        }
    }
    return true;
}

} // namespace boot_romfs_detail

static_assert(
    boot_romfs_detail::ValidatePathList(kSm3dlAppletCoreRomFsPaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlTitleActorRomFsPaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlBootPreloadLargeRomFsPaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlBootPreloadSoundArchivePaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlBootPreloadCommonGameplayPaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlCoopAndAnimRomFsPaths) &&
        boot_romfs_detail::ValidatePathList(kSm3dlExtraJingleStreamPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlTitleActorRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlBootPreloadLargeRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlBootPreloadSoundArchivePaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlBootPreloadCommonGameplayPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlCoopAndAnimRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlAppletCoreRomFsPaths, kSm3dlExtraJingleStreamPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlTitleActorRomFsPaths, kSm3dlBootPreloadLargeRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlTitleActorRomFsPaths, kSm3dlBootPreloadCommonGameplayPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlTitleActorRomFsPaths, kSm3dlCoopAndAnimRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlBootPreloadLargeRomFsPaths, kSm3dlCoopAndAnimRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlBootPreloadSoundArchivePaths, kSm3dlBootPreloadCommonGameplayPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlBootPreloadSoundArchivePaths, kSm3dlExtraJingleStreamPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlBootPreloadCommonGameplayPaths, kSm3dlCoopAndAnimRomFsPaths) &&
        boot_romfs_detail::ArePathListsDisjoint(kSm3dlBootPreloadCommonGameplayPaths, kSm3dlExtraJingleStreamPaths) &&
        boot_romfs_detail::ValidateObjectPrefixList(kSm3dlHotObjectPrefixes),
    "SM3DL boot preload RomFS path lists and prefixes must be valid ASCII, duplicate-free, and non-shadowing");

static_assert(
    kSm3dlBootPreloadMaxLayoutFileBytes <= kSm3dlBootPreloadMaxFileBytes &&
        kSm3dlBootPreloadMaxLocalizedFileBytes <= kSm3dlBootPreloadMaxFileBytes &&
        kSm3dlBootPreloadMaxFileBytes <= kSm3dlBootPreloadMaxFontArchiveBytes &&
        kSm3dlBootPreloadMaxFontArchiveBytes <= kSm3dlBootPreloadMaxSoundArchiveBytes &&
        kSm3dlBootPreloadMaxSoundArchiveBytes <= kSm3dlRomFsPreloadBudgetAppletBytes &&
        kSm3dlRomFsPreloadBudgetAppletBytes <= kSm3dlRomFsPreloadBudgetLeanBytes &&
        kSm3dlRomFsPreloadBudgetLeanBytes <= kSm3dlRomFsPreloadBudgetMediumBytes &&
        kSm3dlRomFsPreloadBudgetMediumBytes <= kSm3dlRomFsPreloadBudgetFullBytes &&
        SelectSm3dlRomFsPreloadBudgetBytes(440ULL << 20, 380ULL << 20) ==
            kSm3dlRomFsPreloadBudgetAppletBytes &&
        SelectSm3dlRomFsPreloadBudgetBytes(1024ULL << 20, 1024ULL << 20) ==
            kSm3dlRomFsPreloadBudgetLeanBytes &&
        SelectSm3dlRomFsPreloadBudgetBytes(3285ULL << 20, 1536ULL << 20) ==
            kSm3dlRomFsPreloadBudgetMediumBytes &&
        SelectSm3dlRomFsPreloadBudgetBytes(3189ULL << 20, 3159ULL << 20) ==
            kSm3dlRomFsPreloadBudgetFullBytes &&
        SelectSm3dlRomFsPreloadBudgetBytes(0U, 0U) == kSm3dlRomFsPreloadBudgetLeanBytes &&
        SelectSm3dlSyncBootPreloadBudgetBytes(440ULL << 20, 380ULL << 20) ==
            kSm3dlRomFsPreloadBudgetAppletBytes &&
        SelectSm3dlSyncBootPreloadBudgetBytes(1024ULL << 20, 1024ULL << 20) ==
            kSm3dlRomFsPreloadBudgetLeanBytes &&
        SelectSm3dlSyncBootPreloadBudgetBytes(3285ULL << 20, 1536ULL << 20) ==
            kSm3dlRomFsSyncBootPreloadCapBytes &&
        SelectSm3dlSyncBootPreloadBudgetBytes(3189ULL << 20, 3159ULL << 20) ==
            kSm3dlRomFsSyncBootPreloadCapBytes &&
        SelectSm3dlSyncBootPreloadBudgetBytes(0U, 0U) == kSm3dlRomFsSyncBootPreloadCapBytes,
    "SM3DL boot RomFS preload budgets must scale cleanly across Switch RAM tiers");

struct Sm3dlRomFsPreloadStats {
    size_t FilesLoaded = 0U;
    uint64_t BytesLoaded = 0U;
    uint64_t BudgetBytes = 0U;
    size_t FilesSkippedBudget = 0U;
    size_t FilesFailedRead = 0U;
};

struct Sm3dlRomFsWarmPlanStats {
    size_t Stage3Ranges = 0U;
    uint64_t Stage3Bytes = 0U;
    size_t Stage4Ranges = 0U;
    uint64_t Stage4Bytes = 0U;
    size_t TotalRanges = 0U;
    uint64_t TotalBytes = 0U;
    uint64_t AsyncBudgetBytes = 0U;
    uint64_t TotalBudgetBytes = 0U;
    uint64_t SyncBudgetBytes = 0U;
    size_t FilesSkippedBudget = 0U;
};

namespace boot_romfs_detail {

struct PlannedRomFsExtent {
    std::string Path;
    uint64_t Offset = 0U;
    uint64_t Size = 0U;
};

template <typename EmitFn>
inline void VisitSyncBootCatalog(
    const StarboardCtr::TitleRomFsReader& reader,
    std::unordered_set<std::string>& seen,
    uint64_t budgetBytes,
    uint64_t& plannedBytes,
    size_t& filesSkippedBudget,
    EmitFn&& onAccepted) {
    const auto enqueuePath = [&](std::string_view rawPath, uint64_t maxSingleBytes) {
        while (!rawPath.empty() && rawPath.front() == '/') {
            rawPath.remove_prefix(1U);
        }
        if (rawPath.empty()) {
            return;
        }
        std::string key(rawPath);
        if (seen.find(key) != seen.end()) {
            return;
        }
        uint64_t absOffset = 0U;
        uint64_t fileSize = 0U;
        if (!reader.LocateFile(reader.Context, key, &absOffset, &fileSize)) {
            return;
        }
        if (fileSize == 0U || fileSize > maxSingleBytes) {
            return;
        }
        if (fileSize > budgetBytes || plannedBytes > budgetBytes - fileSize) {
            ++filesSkippedBudget;
            return;
        }
        seen.insert(key);
        plannedBytes += fileSize;
        onAccepted(PlannedRomFsExtent{std::move(key), absOffset, fileSize});
    };

    const auto enqueueDir = [&](std::string_view dirPrefix, uint64_t maxSingleBytes,
                                std::string_view excludeSubstring = {}) {
        if (reader.ListFiles == nullptr) {
            return;
        }
        std::vector<std::string> listed;
        reader.ListFiles(reader.Context, dirPrefix, listed);
        std::sort(listed.begin(), listed.end());
        for (const std::string& path : listed) {
            if (!excludeSubstring.empty() && path.find(excludeSubstring) != std::string::npos) {
                continue;
            }
            enqueuePath(path, maxSingleBytes);
        }
    };

    // Stage 1a: Boot-critical engine/shader/sound/TitleStage/Mario/Core Layouts (~0.99 MiB)
    // plus RedPepperSound.bcsar (14.42 MiB) so Applet Mode (16 MiB cap) always retains
    // the full CSAR bank alongside core boot tables and TitleStage essentials.
    for (std::string_view path : kSm3dlAppletCoreRomFsPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes);
    }
    enqueueDir("/SoundData/", kSm3dlBootPreloadMaxSoundArchiveBytes, "/stream/");
    enqueuePath("SoundData/RedPepperSound.bcsar", kSm3dlBootPreloadMaxSoundArchiveBytes);

    // Stage 1b: LocalizedData fonts (up to 4 MiB for CJK NARC/SARC Font.szs across
    // JPN/KOR/TWN/CHN) & messages (<= 512 KiB), LayoutData UI/HUD/wipe layouts
    // (<= 256 KiB), and remaining TitleStage actor archives (~2.52 MiB EUR/USA).
    if (reader.ListFiles != nullptr) {
        std::vector<std::string> localized;
        reader.ListFiles(reader.Context, "/LocalizedData/", localized);
        std::sort(localized.begin(), localized.end());
        for (const std::string& path : localized) {
            const std::string_view sv(path);
            const uint64_t cap = sv.ends_with("/Font.szs")
                                     ? kSm3dlBootPreloadMaxFontArchiveBytes
                                     : kSm3dlBootPreloadMaxLocalizedFileBytes;
            enqueuePath(sv, cap);
        }
    }
    enqueueDir("/LayoutData/", kSm3dlBootPreloadMaxLayoutFileBytes);
    for (std::string_view path : kSm3dlTitleActorRomFsPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes);
    }

    // Stage 2: Mario animations, boot/menu streams, and universal World Map / Mario
    // powerup / jingle archives (reproduces the exact 22.67 MiB Lean set under 24 MiB).
    for (std::string_view path : kSm3dlBootPreloadLargeRomFsPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes);
    }
    for (std::string_view path : kSm3dlBootPreloadSoundArchivePaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxSoundArchiveBytes);
    }
    for (std::string_view path : kSm3dlBootPreloadCommonGameplayPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes);
    }
}

template <typename EmitStage3Fn, typename EmitStage4Fn>
inline void VisitExtendedRomFsCatalog(
    const StarboardCtr::TitleRomFsReader& reader,
    std::unordered_set<std::string>& seen,
    uint64_t budgetBytes,
    uint64_t& plannedBytes,
    size_t& filesSkippedBudget,
    EmitStage3Fn&& onStage3,
    EmitStage4Fn&& onStage4) {
    const auto enqueuePath = [&](std::string_view rawPath, uint64_t maxSingleBytes,
                                 bool isStage3) {
        while (!rawPath.empty() && rawPath.front() == '/') {
            rawPath.remove_prefix(1U);
        }
        if (rawPath.empty()) {
            return;
        }
        std::string key(rawPath);
        if (seen.find(key) != seen.end()) {
            return;
        }
        uint64_t absOffset = 0U;
        uint64_t fileSize = 0U;
        if (!reader.LocateFile(reader.Context, key, &absOffset, &fileSize)) {
            return;
        }
        if (fileSize == 0U || fileSize > maxSingleBytes) {
            return;
        }
        if (fileSize > budgetBytes || plannedBytes > budgetBytes - fileSize) {
            ++filesSkippedBudget;
            return;
        }
        seen.insert(key);
        plannedBytes += fileSize;
        PlannedRomFsExtent extent{std::move(key), absOffset, fileSize};
        if (isStage3) {
            onStage3(std::move(extent));
        } else {
            onStage4(std::move(extent));
        }
    };

    const auto enqueueDir = [&](std::string_view dirPrefix, uint64_t maxSingleBytes,
                                bool isStage3) {
        if (reader.ListFiles == nullptr) {
            return;
        }
        std::vector<std::string> listed;
        reader.ListFiles(reader.Context, dirPrefix, listed);
        std::sort(listed.begin(), listed.end());
        for (const std::string& path : listed) {
            enqueuePath(path, maxSingleBytes, isStage3);
        }
    };

    // Stage 3a: Any LocalizedData Font.szs skipped by a tight sync budget (e.g.
    // large CJK fonts in Applet Mode), plus Co-op Luigi models/silhouettes and
    // Mini Mario / Bowser demo animations.
    if (reader.ListFiles != nullptr) {
        std::vector<std::string> localized;
        reader.ListFiles(reader.Context, "/LocalizedData/", localized);
        std::sort(localized.begin(), localized.end());
        for (const std::string& path : localized) {
            const std::string_view sv(path);
            if (sv.ends_with("/Font.szs")) {
                enqueuePath(sv, kSm3dlBootPreloadMaxFontArchiveBytes, /*isStage3=*/true);
            }
        }
    }
    for (std::string_view path : kSm3dlCoopAndAnimRomFsPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/true);
    }
    // Stage 3b: All 418 StageData/*.szs stage definitions (~2.11 MiB total).
    enqueueDir("/StageData/", kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/true);

    // List /ObjectData/ once and reuse the sorted catalog for Stage 3c and Stage 4.
    std::vector<std::string> allObjects;
    if (reader.ListFiles != nullptr) {
        reader.ListFiles(reader.Context, "/ObjectData/", allObjects);
        std::sort(allObjects.begin(), allObjects.end());
    }
    // Stage 3c: Priority 5-Castle / Bowser (KoopaSecondStage), bosses, Thwomps,
    // common enemies/blocks/items/warps/lifts, and early stages.
    for (std::string_view objPrefix : kSm3dlHotObjectPrefixes) {
        const std::string_view relPrefix =
            (!objPrefix.empty() && objPrefix.front() == '/') ? objPrefix.substr(1U) : objPrefix;
        for (const std::string& path : allObjects) {
            const std::string_view sv(path);
            if (sv.starts_with(objPrefix) || sv.starts_with(relPrefix)) {
                enqueuePath(sv, kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/true);
            }
        }
    }
    // Stage 3d: Short non-looping goal fanfare / gift / castle-entry streams
    // (large looping BGM .bcstm tracks stay streamed).
    for (std::string_view path : kSm3dlExtraJingleStreamPaths) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/true);
    }
    // Stage 4 (Full 128 MiB Switch Title-Override): all remaining non-stream
    // ObjectData, SystemData, and EffectData archives (100% of all 1,683
    // non-stream files fit under 128 MiB).
    for (const std::string& path : allObjects) {
        enqueuePath(path, kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/false);
    }
    enqueueDir("/SystemData/", kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/false);
    enqueueDir("/EffectData/", kSm3dlBootPreloadMaxFileBytes, /*isStage3=*/false);
}

} // namespace boot_romfs_detail

inline Sm3dlRomFsPreloadStats BuildSm3dlBootVirtualRomFsFilesWithBudget(
    const StarboardCtr::TitleRomFsReader& reader,
    std::vector<StarboardCtr::TitleVirtualRomFsFile>& outFiles,
    uint64_t budgetBytes = QuerySm3dlSyncBootPreloadBudgetBytes()) {
    Sm3dlRomFsPreloadStats stats{};
    stats.BudgetBytes = budgetBytes;
    if (reader.LocateFile == nullptr || reader.ReadRange == nullptr || budgetBytes == 0U) {
        return stats;
    }

    std::vector<boot_romfs_detail::PlannedRomFsExtent> pending;
    pending.reserve(budgetBytes > kSm3dlRomFsPreloadBudgetLeanBytes ? 1728U : 256U);
    std::unordered_set<std::string> seen;
    seen.reserve(budgetBytes > kSm3dlRomFsPreloadBudgetLeanBytes ? 2048U : 384U);
    uint64_t plannedBytes = 0U;

    const auto pushExtent = [&](boot_romfs_detail::PlannedRomFsExtent extent) {
        pending.push_back(std::move(extent));
    };

    boot_romfs_detail::VisitSyncBootCatalog(
        reader, seen, budgetBytes, plannedBytes, stats.FilesSkippedBudget, pushExtent);

    // Stage 3 & 4 when an explicit budget > 24 MiB is requested (tests / callers).
    // Shipping boot calls BuildSm3dlBootVirtualRomFsFiles capped at <= 24 MiB and
    // streams Stage 3 & 4 asynchronously via PlanSm3dlBootRomFsWarmRanges.
    if (budgetBytes > kSm3dlRomFsPreloadBudgetLeanBytes) {
        boot_romfs_detail::VisitExtendedRomFsCatalog(
            reader, seen, budgetBytes, plannedBytes, stats.FilesSkippedBudget,
            pushExtent, pushExtent);
    }

    // Sort by base RomFS byte offset so Switch microSD reads execute in one
    // forward sequential sweep with minimal seeks.
    std::sort(pending.begin(), pending.end(),
              [](const boot_romfs_detail::PlannedRomFsExtent& a,
                 const boot_romfs_detail::PlannedRomFsExtent& b) noexcept {
                  return a.Offset < b.Offset;
              });

    outFiles.reserve(outFiles.size() + pending.size());
    for (const auto& item : pending) {
        std::vector<uint8_t> bytes(static_cast<size_t>(item.Size));
        if (!reader.ReadRange(reader.Context, item.Offset, bytes)) {
            ++stats.FilesFailedRead;
            continue;
        }
        StarboardCtr::TitleVirtualRomFsFile vf{};
        vf.Path = item.Path;
        vf.VirtualSize = item.Size;
        vf.StaticData = std::move(bytes);
        outFiles.push_back(std::move(vf));
        ++stats.FilesLoaded;
        stats.BytesLoaded += item.Size;
    }

    return stats;
}

inline void BuildSm3dlBootVirtualRomFsFiles(
    const StarboardCtr::TitleRomFsReader& reader,
    std::vector<StarboardCtr::TitleVirtualRomFsFile>& outFiles) {
    const auto stats = BuildSm3dlBootVirtualRomFsFilesWithBudget(
        reader, outFiles, QuerySm3dlSyncBootPreloadBudgetBytes());
    std::fprintf(
        stderr,
        "SM3DL_BOOT_ROMFS files=%zu bytes=%llu (%.2f MiB) sync_budget=%llu (%.0f MiB) "
        "skipped_budget=%zu failed=%zu\n",
        stats.FilesLoaded,
        static_cast<unsigned long long>(stats.BytesLoaded),
        static_cast<double>(stats.BytesLoaded) / (1024.0 * 1024.0),
        static_cast<unsigned long long>(stats.BudgetBytes),
        static_cast<double>(stats.BudgetBytes) / (1024.0 * 1024.0),
        stats.FilesSkippedBudget,
        stats.FilesFailedRead);
}

// Metadata-only planner for TitleHooks::PlanBootRomFsWarmRanges.
// Never invokes reader.ReadRange: collects priority-ordered Stage 3 (sorted
// ascending by base RomFS byte offset) followed by Stage 4 (sorted ascending)
// for Medium (48 MiB total -> 24 MiB async) and Full (128 MiB total -> 104 MiB
// async) Switch tiers while leaving *outSyncPrefixBytes = 0 because Stage 1+2
// (<= 24 MiB) is already preloaded on romFsSetupThread by
// BuildSm3dlBootVirtualRomFsFiles.
inline Sm3dlRomFsWarmPlanStats PlanSm3dlBootRomFsWarmRangesWithBudget(
    const StarboardCtr::TitleRomFsReader& reader,
    std::vector<StarboardCtr::TitleRomFsWarmRange>& outRanges,
    uint64_t* outSyncPrefixBytes,
    uint64_t totalBudgetBytes = QuerySm3dlRomFsPreloadBudgetBytes(),
    uint64_t syncBudgetBytes = QuerySm3dlSyncBootPreloadBudgetBytes()) {
    outRanges.clear();
    if (outSyncPrefixBytes != nullptr) {
        *outSyncPrefixBytes = 0U;
    }

    const uint64_t cappedSync =
        syncBudgetBytes < totalBudgetBytes ? syncBudgetBytes : totalBudgetBytes;
    const uint64_t asyncBudget = totalBudgetBytes - cappedSync;

    Sm3dlRomFsWarmPlanStats stats{};
    stats.TotalBudgetBytes = totalBudgetBytes;
    stats.SyncBudgetBytes = cappedSync;
    stats.AsyncBudgetBytes = asyncBudget;
    if (reader.LocateFile == nullptr || asyncBudget == 0U) {
        return stats;
    }

    std::unordered_set<std::string> seen;
    seen.reserve(2048U);

    // Mark Stage 1+2 sync boot files in `seen` so standalone callers on an
    // unmodified TitleRomFsReader never duplicate files already owned by
    // BuildSm3dlBootVirtualRomFsFiles (inside CtrLayeredRomFs::BuildWithWarmPlan,
    // LocateFile also skips MemoryBuffer entries automatically).
    uint64_t syncSeenBytes = 0U;
    size_t syncSkippedUnused = 0U;
    boot_romfs_detail::VisitSyncBootCatalog(
        reader, seen, cappedSync, syncSeenBytes, syncSkippedUnused,
        [](boot_romfs_detail::PlannedRomFsExtent&&) noexcept {});

    std::vector<boot_romfs_detail::PlannedRomFsExtent> stage3Pending;
    std::vector<boot_romfs_detail::PlannedRomFsExtent> stage4Pending;
    stage3Pending.reserve(768U);
    stage4Pending.reserve(1024U);
    uint64_t asyncPlannedBytes = 0U;

    boot_romfs_detail::VisitExtendedRomFsCatalog(
        reader, seen, asyncBudget, asyncPlannedBytes, stats.FilesSkippedBudget,
        [&](boot_romfs_detail::PlannedRomFsExtent extent) {
            stats.Stage3Bytes += extent.Size;
            stage3Pending.push_back(std::move(extent));
        },
        [&](boot_romfs_detail::PlannedRomFsExtent extent) {
            stats.Stage4Bytes += extent.Size;
            stage4Pending.push_back(std::move(extent));
        });

    const auto byAscendingOffset =
        [](const boot_romfs_detail::PlannedRomFsExtent& a,
           const boot_romfs_detail::PlannedRomFsExtent& b) noexcept {
            return a.Offset < b.Offset;
        };
    std::sort(stage3Pending.begin(), stage3Pending.end(), byAscendingOffset);
    std::sort(stage4Pending.begin(), stage4Pending.end(), byAscendingOffset);

    outRanges.reserve(stage3Pending.size() + stage4Pending.size());
    for (const auto& item : stage3Pending) {
        outRanges.push_back(StarboardCtr::TitleRomFsWarmRange{item.Offset, item.Size});
    }
    for (const auto& item : stage4Pending) {
        outRanges.push_back(StarboardCtr::TitleRomFsWarmRange{item.Offset, item.Size});
    }

    stats.Stage3Ranges = stage3Pending.size();
    stats.Stage4Ranges = stage4Pending.size();
    stats.TotalRanges = outRanges.size();
    stats.TotalBytes = stats.Stage3Bytes + stats.Stage4Bytes;
    return stats;
}

inline void PlanSm3dlBootRomFsWarmRanges(
    const StarboardCtr::TitleRomFsReader& reader,
    std::vector<StarboardCtr::TitleRomFsWarmRange>& outRanges,
    uint64_t* outSyncPrefixBytes) {
    const auto stats = PlanSm3dlBootRomFsWarmRangesWithBudget(
        reader, outRanges, outSyncPrefixBytes);
    std::fprintf(
        stderr,
        "SM3DL_BOOT_ROMFS_PLAN stage3=%zu(%.2f MiB) stage4=%zu(%.2f MiB) "
        "async=%.2f/%.0f MiB total_budget=%.0f MiB skipped_budget=%zu\n",
        stats.Stage3Ranges,
        static_cast<double>(stats.Stage3Bytes) / (1024.0 * 1024.0),
        stats.Stage4Ranges,
        static_cast<double>(stats.Stage4Bytes) / (1024.0 * 1024.0),
        static_cast<double>(stats.TotalBytes) / (1024.0 * 1024.0),
        static_cast<double>(stats.AsyncBudgetBytes) / (1024.0 * 1024.0),
        static_cast<double>(stats.TotalBudgetBytes) / (1024.0 * 1024.0),
        stats.FilesSkippedBudget);
}

} // namespace Sm3dlSwitch
