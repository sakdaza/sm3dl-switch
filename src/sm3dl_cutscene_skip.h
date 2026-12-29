#pragma once

// Super Mario 3D Land native cutscene skip engine (all 6 retail regions / 11 ROMs).
//
// Zero timed input injection: hooks CinemaScene::NrvPlay::execute directly via
// its verified vtable slot, validates CinemaScene and DemoStateBase live in
// guest RAM, preserves Photo Album unlock bits in SaveFile + 0x1A (including
// DemoEndRollCompleteStage's second PhotoComplete layout at demoState + 0x2C),
// and sets DemoStateBase::mIsDead (+0x10) = 1.
//
// Once mIsDead != 0, DemoStateBase::update() returns 1 on that exact tick,
// CinemaScene::NrvPlay::execute runs the native 10-frame BGM fadeout and
// CinemaScene::kill(), and ProductSequence natively sets the demo-watched flag
// in SaveFile + 0x1C, triggers save, and transitions cleanly to the next scene
// (e.g. World Map).
//
// Verified against real retail code.bin dumps for:
//   - EUR Rev 0/1/2 (CTR-P-AREP) & JPN Rev 0/1/2 (CTR-P-AREJ)
//   - USA Rev 0/1   (CTR-P-AREE, exact -8 code delta, identical vtables)
//   - KOR v0 (CTR-P-AREK), TWN v0 (CTR-P-AREW), CHN v0 (CTR-N-JREC)

#include "starboard_build_signature.h"
#include "starboard_cutscene_skip.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Sm3dlSwitch {

struct Sm3dlCutsceneBuildAddresses {
    uint32_t CinemaSceneVtable = 0U;
    uint32_t CinemaSceneNrvPlaySlot = 0U;
    uint32_t CinemaSceneNrvPlayOrigPc = 0U;
    uint32_t DemoWorldIntervalVtable = 0U;
    uint32_t DemoOpeningVtable = 0U;
    uint32_t DemoLuigiLetterVtable = 0U;
    uint32_t DemoLastLetterVtable = 0U;
    uint32_t DemoEndRollVtable = 0U;
    uint32_t DemoLuigiRescueVtable = 0U;
    uint32_t DemoStateDefaultVtable = 0U;
    uint32_t PhotoLayoutVtable = 0U;

    [[nodiscard]] constexpr bool Valid() const noexcept {
        if (CinemaSceneVtable == 0U || CinemaSceneNrvPlaySlot == 0U ||
            CinemaSceneNrvPlayOrigPc == 0U || DemoWorldIntervalVtable == 0U ||
            DemoOpeningVtable == 0U || DemoLuigiLetterVtable == 0U ||
            DemoLastLetterVtable == 0U || DemoEndRollVtable == 0U ||
            DemoLuigiRescueVtable == 0U || DemoStateDefaultVtable == 0U ||
            PhotoLayoutVtable == 0U) {
            return false;
        }
        const std::array<uint32_t, 9> vtables{{
            CinemaSceneVtable,
            DemoWorldIntervalVtable,
            DemoOpeningVtable,
            DemoLuigiLetterVtable,
            DemoLastLetterVtable,
            DemoEndRollVtable,
            DemoLuigiRescueVtable,
            DemoStateDefaultVtable,
            PhotoLayoutVtable,
        }};
        for (size_t i = 0U; i < vtables.size(); ++i) {
            for (size_t j = i + 1U; j < vtables.size(); ++j) {
                if (vtables[i] == vtables[j]) {
                    return false;
                }
            }
        }
        return true;
    }
};

// Verified 12-entry photo name table (EU/JP/US 0x003E2968, KR/TW/CN 0x003E9360).
// Bit index i corresponds to bit (1u << i) in uint16_t at SaveFile + 0x1A.
inline constexpr std::array<std::string_view, 12U> kSm3dlPhotoNames{{
    "PhotoOpening",         // bit 0
    "PhotoWorldInterval01", // bit 1
    "PhotoWorldInterval02", // bit 2
    "PhotoWorldInterval03", // bit 3
    "PhotoWorldInterval04", // bit 4
    "PhotoWorldInterval05", // bit 5
    "PhotoWorldInterval06", // bit 6
    "PhotoWorldInterval07", // bit 7
    "PhotoEnding",          // bit 8
    "PhotoEndingLuigi",     // bit 9
    "PhotoLuigi",           // bit 10
    "PhotoComplete",        // bit 11
}};

[[nodiscard]] constexpr int FindSm3dlPhotoBitIndex(std::string_view photoName) noexcept {
    for (size_t i = 0U; i < kSm3dlPhotoNames.size(); ++i) {
        if (kSm3dlPhotoNames[i] == photoName) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

class Sm3dlCutsceneSkip {
  public:
    static constexpr uint32_t kHeapMin = 0x08000000U;
    static constexpr uint32_t kHeapMax = 0x1C000000U;
    static constexpr uint32_t kCinemaSceneAliveOff = 0x30U;
    static constexpr uint32_t kCinemaSceneStageSafeStrOff = 0x34U;
    static constexpr uint32_t kSafeStringCstrOff = 0x04U;
    static constexpr uint32_t kCinemaSceneDemoStateOff = 0x3CU;
    static constexpr uint32_t kDemoStateDemoDirOff = 0x08U;
    static constexpr uint32_t kDemoStateStageNameOff = 0x0CU;
    static constexpr uint32_t kDemoStateIsDeadOff = 0x10U;
    static constexpr uint32_t kDemoEndRollCompletePhotoOff = 0x2CU;
    static constexpr uint32_t kDemoDirPhotoLayoutOff = 0x3CU;
    static constexpr uint32_t kPhotoLayoutNameOff = 0x30U;
    static constexpr uint32_t kSaveFilePhotoBitsOff = 0x1AU;
    static constexpr uint32_t kMaxMissedUpdateTicks = 3U;
    static constexpr std::string_view kExcludedStageName = "DemoGameOverStage";

    struct Stats {
        uint64_t SkipsTriggered = 0U;
        uint64_t PhotosUnlocked = 0U;
        uint64_t ExcludedDetections = 0U;
    };

    [[nodiscard]] const Stats& GetStats() const noexcept { return mStats; }

    // Safe to call from any thread (host UI thread or guest thread).
    [[nodiscard]] StarboardCtr::CutsceneSkipStatus QueryStatus() const noexcept {
        StarboardCtr::CutsceneSkipStatus status{};
        status.Mode = StarboardCtr::CutsceneSkipTriggerMode::HoldPlus;
        status.HoldDurationSec = StarboardCtr::CutsceneSkipController::kDefaultHoldDurationSec;
        const uint8_t st = mPublishedState.load(std::memory_order_acquire);
        status.Active = (st != kStateInactive);
        status.Waiting = (st == kStateWaiting);
        return status;
    }

    // Safe to call from the host UI thread when Hold-(+) reaches 100%.
    [[nodiscard]] bool TriggerSkip() noexcept {
        uint8_t expected = kStateWaiting;
        return mPublishedState.compare_exchange_strong(
            expected, kStateSkipRequested, std::memory_order_acq_rel,
            std::memory_order_acquire);
    }

    [[nodiscard]] bool HasActiveCutscene() const noexcept {
        return mPublishedState.load(std::memory_order_acquire) != kStateInactive ||
               mActiveCinemaScene != 0U;
    }

    // Clears all live cutscene state on savestate restore, reset, or scene exit.
    void Reset() noexcept {
        mPublishedState.store(kStateInactive, std::memory_order_release);
        mActiveCinemaScene = 0U;
        mActiveDemoState = 0U;
        mActiveDemoVtable = 0U;
        mTickedSinceUpdate = false;
        mMissedUpdateTicks = 0U;
    }

    // Called from CinemaScene::NrvPlay::execute trampoline on the guest thread.
    // Never mutates guest registers or stack; tail-branches back to original PC.
    template <typename Memory>
    void OnCinemaSceneNrvPlay(Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
                              uint32_t activeSaveFile, uint32_t nerveKeeper) noexcept {
        if (!addrs.Valid() || !IsValidHeapPtr(nerveKeeper)) {
            Reset();
            return;
        }
        uint32_t cinemaScene = 0U;
        uint32_t csVt = 0U;
        uint8_t csAlive = 0U;
        uint32_t demoState = 0U;
        uint32_t demoVt = 0U;
        uint8_t isDead = 1U;
        if (!ReadU32(memory, nerveKeeper, cinemaScene) || !IsValidHeapPtr(cinemaScene) ||
            !ReadU32(memory, cinemaScene, csVt) || csVt != addrs.CinemaSceneVtable ||
            !ReadU8(memory, cinemaScene + kCinemaSceneAliveOff, csAlive) || csAlive == 0U ||
            !ReadU32(memory, cinemaScene + kCinemaSceneDemoStateOff, demoState) ||
            !IsValidHeapPtr(demoState) ||
            !ReadU32(memory, demoState, demoVt) ||
            !ReadU8(memory, demoState + kDemoStateIsDeadOff, isDead)) {
            Reset();
            return;
        }
        if (isDead != 0U) {
            Reset();
            return;
        }
        if (!IsSkippableDemoState(memory, addrs, cinemaScene, demoState, demoVt)) {
            if (demoVt == addrs.DemoStateDefaultVtable) {
                ++mStats.ExcludedDetections;
            }
            Reset();
            return;
        }

        if (cinemaScene != mActiveCinemaScene || demoState != mActiveDemoState ||
            demoVt != mActiveDemoVtable) {
            mActiveCinemaScene = cinemaScene;
            mActiveDemoState = demoState;
            mActiveDemoVtable = demoVt;
            mPublishedState.store(kStateWaiting, std::memory_order_release);
        }
        mTickedSinceUpdate = true;
        mMissedUpdateTicks = 0U;

        (void)ApplyPendingSkip(memory, addrs, activeSaveFile);
    }

    // Called once per frame on the guest thread while HasActiveCutscene() is true.
    // Monitors scene liveness, applies any pending skip immediately, and clears
    // state as soon as CinemaScene exits so no stale pill remains during gameplay.
    template <typename Memory>
    void Update(Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
                uint32_t activeSaveFile) noexcept {
        if (!addrs.Valid() || mActiveCinemaScene == 0U || mActiveDemoState == 0U) {
            Reset();
            return;
        }
        uint32_t csVt = 0U;
        uint8_t csAlive = 0U;
        uint32_t demoState = 0U;
        uint32_t demoVt = 0U;
        uint8_t isDead = 1U;
        if (!ReadU32(memory, mActiveCinemaScene, csVt) || csVt != addrs.CinemaSceneVtable ||
            !ReadU8(memory, mActiveCinemaScene + kCinemaSceneAliveOff, csAlive) || csAlive == 0U ||
            !ReadU32(memory, mActiveCinemaScene + kCinemaSceneDemoStateOff, demoState) ||
            demoState != mActiveDemoState ||
            !ReadU32(memory, demoState, demoVt) || demoVt != mActiveDemoVtable ||
            !ReadU8(memory, demoState + kDemoStateIsDeadOff, isDead) || isDead != 0U) {
            Reset();
            return;
        }

        if (ApplyPendingSkip(memory, addrs, activeSaveFile)) {
            return;
        }

        if (mTickedSinceUpdate) {
            mTickedSinceUpdate = false;
            mMissedUpdateTicks = 0U;
        } else {
            ++mMissedUpdateTicks;
            if (mMissedUpdateTicks >= kMaxMissedUpdateTicks) {
                Reset();
            }
        }
    }

  private:
    static constexpr uint8_t kStateInactive = 0U;
    static constexpr uint8_t kStateWaiting = 1U;
    static constexpr uint8_t kStateSkipRequested = 2U;
    static constexpr uint8_t kStateSkipping = 3U;

    [[nodiscard]] static constexpr bool IsValidHeapPtr(uint32_t addr) noexcept {
        return (addr & 3U) == 0U && addr >= kHeapMin && addr < kHeapMax;
    }

    [[nodiscard]] static constexpr bool IsValidStringPtr(uint32_t addr) noexcept {
        return (addr >= 0x00100000U && addr < 0x01000000U) ||
               (addr >= kHeapMin && addr < kHeapMax);
    }

    template <typename Memory>
    [[nodiscard]] static bool ReadU8(Memory& memory, uint32_t addr, uint8_t& out) noexcept {
        return memory.IsMapped(addr, 1U) && memory.Read8(addr, &out);
    }

    template <typename Memory>
    [[nodiscard]] static bool ReadU16(Memory& memory, uint32_t addr, uint16_t& out) noexcept {
        return memory.IsMapped(addr, 2U) && memory.Read16(addr, &out);
    }

    template <typename Memory>
    [[nodiscard]] static bool ReadU32(Memory& memory, uint32_t addr, uint32_t& out) noexcept {
        return memory.IsMapped(addr, 4U) && memory.Read32(addr, &out);
    }

    template <typename Memory>
    [[nodiscard]] static bool WriteU8(Memory& memory, uint32_t addr, uint8_t val) noexcept {
        if (!memory.IsMapped(addr, 1U)) {
            return false;
        }
        const std::array<uint8_t, 1> bytes{val};
        return memory.WriteHostBytes(addr, bytes);
    }

    template <typename Memory>
    [[nodiscard]] static bool WriteU16(Memory& memory, uint32_t addr, uint16_t val) noexcept {
        if (!memory.IsMapped(addr, 2U)) {
            return false;
        }
        std::array<uint8_t, 2> bytes{};
        StarboardCtr::WriteLe16(bytes.data(), val);
        return memory.WriteHostBytes(addr, bytes);
    }

    template <typename Memory, size_t N>
    [[nodiscard]] static bool ReadGuestAsciiCString(
        Memory& memory, uint32_t addr, std::array<char, N>& out) noexcept {
        out = {};
        if (!IsValidStringPtr(addr)) {
            return false;
        }
        for (size_t i = 0U; i + 1U < N; ++i) {
            uint8_t byte = 0U;
            if (!ReadU8(memory, addr + static_cast<uint32_t>(i), byte)) {
                out = {};
                return false;
            }
            if (byte == 0U) {
                out[i] = '\0';
                return i > 0U;
            }
            if (byte < 0x20U || byte > 0x7EU) {
                out = {};
                return false;
            }
            out[i] = static_cast<char>(byte);
        }
        out = {};
        return false;
    }

    template <typename Memory, size_t N>
    [[nodiscard]] static bool ReadDemoStageName(
        Memory& memory, uint32_t cinemaScene, uint32_t demoState,
        std::array<char, N>& out) noexcept {
        uint32_t namePtr = 0U;
        if (ReadU32(memory, demoState + kDemoStateStageNameOff, namePtr) &&
            ReadGuestAsciiCString(memory, namePtr, out)) {
            return true;
        }
        uint32_t safeStrPtr = 0U;
        uint32_t cstrPtr = 0U;
        if (ReadU32(memory, cinemaScene + kCinemaSceneStageSafeStrOff, safeStrPtr) &&
            IsValidHeapPtr(safeStrPtr) &&
            ReadU32(memory, safeStrPtr + kSafeStringCstrOff, cstrPtr) &&
            ReadGuestAsciiCString(memory, cstrPtr, out)) {
            return true;
        }
        out = {};
        return false;
    }

    template <typename Memory>
    [[nodiscard]] static bool IsSkippableDemoState(
        Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
        uint32_t cinemaScene, uint32_t demoState, uint32_t demoVt) noexcept {
        if (demoVt == addrs.DemoWorldIntervalVtable ||
            demoVt == addrs.DemoOpeningVtable ||
            demoVt == addrs.DemoLuigiLetterVtable ||
            demoVt == addrs.DemoLastLetterVtable ||
            demoVt == addrs.DemoEndRollVtable ||
            demoVt == addrs.DemoLuigiRescueVtable) {
            return true;
        }
        if (demoVt == addrs.DemoStateDefaultVtable) {
            std::array<char, 64> stageName{};
            if (!ReadDemoStageName(memory, cinemaScene, demoState, stageName)) {
                return false;
            }
            const std::string_view name(stageName.data());
            return !name.empty() && name != kExcludedStageName;
        }
        return false;
    }

    template <typename Memory>
    void TryUnlockPhotoFromLayout(Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
                                  uint32_t activeSaveFile, uint32_t photoLayout) noexcept {
        if (activeSaveFile == 0U || !IsValidHeapPtr(photoLayout)) {
            return;
        }
        uint32_t plVt = 0U;
        uint32_t namePtr = 0U;
        if (!ReadU32(memory, photoLayout, plVt) || plVt != addrs.PhotoLayoutVtable ||
            !ReadU32(memory, photoLayout + kPhotoLayoutNameOff, namePtr)) {
            return;
        }
        std::array<char, 48> photoName{};
        if (!ReadGuestAsciiCString(memory, namePtr, photoName)) {
            return;
        }
        const int bitIdx = FindSm3dlPhotoBitIndex(std::string_view(photoName.data()));
        if (bitIdx < 0 || bitIdx >= static_cast<int>(kSm3dlPhotoNames.size())) {
            return;
        }
        uint16_t mask = 0U;
        if (!ReadU16(memory, activeSaveFile + kSaveFilePhotoBitsOff, mask)) {
            return;
        }
        const uint16_t bit = static_cast<uint16_t>(1U << static_cast<unsigned>(bitIdx));
        const uint16_t nextMask = static_cast<uint16_t>(mask | bit);
        if (nextMask != mask && WriteU16(memory, activeSaveFile + kSaveFilePhotoBitsOff, nextMask)) {
            ++mStats.PhotosUnlocked;
        }
    }

    template <typename Memory>
    void PreservePhotoAlbumUnlocks(Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
                                   uint32_t activeSaveFile) noexcept {
        if (activeSaveFile == 0U || !IsValidHeapPtr(mActiveDemoState)) {
            return;
        }
        // Standard postcard/photo cutscenes store PhotoLayout* at [demoDir + 0x3C].
        uint32_t demoDir = 0U;
        uint32_t photoLayout = 0U;
        if (ReadU32(memory, mActiveDemoState + kDemoStateDemoDirOff, demoDir) &&
            IsValidHeapPtr(demoDir) &&
            ReadU32(memory, demoDir + kDemoDirPhotoLayoutOff, photoLayout) &&
            IsValidHeapPtr(photoLayout)) {
            TryUnlockPhotoFromLayout(memory, addrs, activeSaveFile, photoLayout);
        }
        // DemoEndRollCompleteStage constructs a second PhotoLayout ("PhotoComplete")
        // stored directly at [demoState + 0x2C].
        if (mActiveDemoVtable == addrs.DemoEndRollVtable) {
            uint32_t completePhoto = 0U;
            if (ReadU32(memory, mActiveDemoState + kDemoEndRollCompletePhotoOff, completePhoto) &&
                IsValidHeapPtr(completePhoto)) {
                TryUnlockPhotoFromLayout(memory, addrs, activeSaveFile, completePhoto);
            }
        }
    }

    template <typename Memory>
    bool ApplyPendingSkip(Memory& memory, const Sm3dlCutsceneBuildAddresses& addrs,
                          uint32_t activeSaveFile) noexcept {
        uint8_t expected = kStateSkipRequested;
        if (!mPublishedState.compare_exchange_strong(
                expected, kStateSkipping, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return false;
        }
        PreservePhotoAlbumUnlocks(memory, addrs, activeSaveFile);
        if (WriteU8(memory, mActiveDemoState + kDemoStateIsDeadOff, 1U)) {
            ++mStats.SkipsTriggered;
            return true;
        }
        Reset();
        return false;
    }

    std::atomic<uint8_t> mPublishedState{kStateInactive};
    uint32_t mActiveCinemaScene = 0U;
    uint32_t mActiveDemoState = 0U;
    uint32_t mActiveDemoVtable = 0U;
    bool mTickedSinceUpdate = false;
    uint32_t mMissedUpdateTicks = 0U;
    Stats mStats{};
};

} // namespace Sm3dlSwitch
