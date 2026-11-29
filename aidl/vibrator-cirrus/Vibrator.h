/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/vibrator/BnVibrator.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct mixer;

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

class Vibrator : public BnVibrator {
  public:
    Vibrator();
    ~Vibrator() override;

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedPrimitives(
            std::vector<CompositePrimitive>* _aidl_return) override;
    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* _aidl_return) override;
    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, Effect effect,
                                      EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* resonantFreqHz) override;
    ndk::ScopedAStatus getQFactor(float* qFactor) override;
    ndk::ScopedAStatus getFrequencyResolution(float* freqResolutionHz) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* freqMinimumHz) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* supported) override;
    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override;

  private:
    bool openCirrusInputDevice();
    bool findCalibrationSysfsPath(std::string* outPath) const;
    void loadCalibrationData();
    void loadWaveformConfig();
    void initMixer();
    void setMixerControl(const char* name, int value);
    void setMixerControlsForEffect(int32_t effectId);

    bool setGainPercentLocked(int32_t gainPct);
    bool uploadAndPlayLocked(uint16_t effectIndex, uint16_t durationMs);
    void stopLocked();

    void scheduleCallback(int32_t delayMs, const std::shared_ptr<IVibratorCallback>& callback);
    void cancelCallback();
    void callbackLoop();

    int mInputFd = -1;
    int16_t mActiveEffectId = -1;
    int32_t mLongVibId = 35;

    std::unordered_map<int32_t, int32_t> mEffectIdMap;
    std::unordered_set<int32_t> mNoDvlIds;
    std::unordered_set<int32_t> mNoSvcIds;

    struct mixer* mMixer = nullptr;

    std::mutex mIoMutex;

    std::mutex mCbMutex;
    std::condition_variable mCbCv;
    std::thread mCbThread;
    bool mCbStop = false;
    bool mCbPending = false;
    uint64_t mCbGeneration = 0;
    int32_t mCbDelayMs = 0;
    std::shared_ptr<IVibratorCallback> mCbTarget;
};

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
