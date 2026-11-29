/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "VibratorCirrus"

#include "Vibrator.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>
#include <linux/input.h>
#include <tinyalsa/asoundlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

namespace {

constexpr char kInputDir[] = "/dev/input";
constexpr char kSysInputDir[] = "/sys/class/input";
constexpr char kCirrusDeviceName[] = "cs40l26";
constexpr char kWaveformConfPath[] = "/odm/etc/waveform_conf.xml";
constexpr char kCalZPath[] = "/mnt/vendor/persist/haptics/vib_cal_z";
constexpr char kCalF0Path[] = "/mnt/vendor/persist/haptics/vib_cal_f0";

constexpr int32_t kDefaultLongVibId = 35;
constexpr uint16_t kCs40l26RamBankId = 0;
constexpr int32_t kMaxGainPct = 100;
constexpr int32_t kMinAmplitudePct = 34;

struct EffectSpec {
    Effect effect;
    int32_t effectId;
    int32_t durationMs;
};

constexpr EffectSpec kSupportedEffects[] = {
        {Effect::CLICK, 0, 20},        {Effect::DOUBLE_CLICK, 1, 100},
        {Effect::TICK, 2, 20},         {Effect::THUD, 3, 20},
        {Effect::POP, 4, 20},          {Effect::HEAVY_CLICK, 5, 25},
        {Effect::TEXTURE_TICK, 21, 15},
};

const EffectSpec* findEffectSpec(Effect effect) {
    for (const auto& spec : kSupportedEffects) {
        if (spec.effect == effect) {
            return &spec;
        }
    }
    return nullptr;
}

float strengthToAmplitude(EffectStrength strength) {
    switch (strength) {
        case EffectStrength::LIGHT:
            return 0.5f;
        case EffectStrength::MEDIUM:
            return 0.75f;
        case EffectStrength::STRONG:
            return 1.0f;
        default:
            return 1.0f;
    }
}

bool containsCaseInsensitive(const std::string& haystack, const char* needle) {
    std::string lowerHaystack = haystack;
    for (char& ch : lowerHaystack) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    std::string lowerNeedle(needle);
    for (char& ch : lowerNeedle) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return lowerHaystack.find(lowerNeedle) != std::string::npos;
}

bool extractTagContent(const std::string& xml, const std::string& tag, size_t startPos,
                       std::string* outContent, size_t* outEndPos) {
    const std::string openTag = "<" + tag + ">";
    const std::string closeTag = "</" + tag + ">";
    size_t openIdx = xml.find(openTag, startPos);
    if (openIdx == std::string::npos) {
        return false;
    }
    size_t contentStart = openIdx + openTag.size();
    size_t closeIdx = xml.find(closeTag, contentStart);
    if (closeIdx == std::string::npos) {
        return false;
    }
    *outContent = xml.substr(contentStart, closeIdx - contentStart);
    if (outEndPos != nullptr) {
        *outEndPos = closeIdx + closeTag.size();
    }
    return true;
}

void parseCommaSeparatedInts(const std::string& csv, std::unordered_set<int32_t>* outSet) {
    for (const auto& token : ::android::base::Split(csv, ",")) {
        std::string trimmed = ::android::base::Trim(token);
        if (trimmed.empty()) {
            continue;
        }
        char* endPtr = nullptr;
        long val = std::strtol(trimmed.c_str(), &endPtr, 10);
        if (endPtr != trimmed.c_str() && *endPtr == '\0') {
            outSet->insert(static_cast<int32_t>(val));
        }
    }
}

bool readCalValue(const char* path, int32_t* outVal) {
    std::string raw;
    if (!::android::base::ReadFileToString(path, &raw)) {
        return false;
    }
    std::string trimmed = ::android::base::Trim(raw);
    if (trimmed.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    long val = std::strtol(trimmed.c_str(), &endPtr, 0);
    if (endPtr == trimmed.c_str() || val <= 0) {
        return false;
    }
    *outVal = static_cast<int32_t>(val);
    return true;
}

bool writeHexSysfs(const std::string& path, int32_t value) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%x", static_cast<unsigned int>(value));
    if (!::android::base::WriteStringToFile(buf, path)) {
        LOG(WARNING) << "Failed to write " << buf << " to " << path << ": " << strerror(errno);
        return false;
    }
    return true;
}

int writeInputEvent(int fd, uint16_t type, uint16_t code, int32_t value) {
    struct input_event ev{};
    ev.type = type;
    ev.code = code;
    ev.value = value;

    ssize_t ret;
    do {
        ret = TEMP_FAILURE_RETRY(write(fd, &ev, sizeof(ev)));
    } while (ret == -1 && errno == EINTR);

    return (ret == static_cast<ssize_t>(sizeof(ev))) ? 0 : -errno;
}

}  // namespace

Vibrator::Vibrator() : mLongVibId(kDefaultLongVibId) {
    loadWaveformConfig();
    if (!openCirrusInputDevice()) {
        LOG(ERROR) << "Failed to find cs40l26 input device";
    } else {
        loadCalibrationData();
    }
    initMixer();
    mCbThread = std::thread(&Vibrator::callbackLoop, this);
    LOG(INFO) << "Cirrus CS40L26 Vibrator HAL initialized (fd=" << mInputFd
              << ", long_vib_id=" << mLongVibId << ")";
}

Vibrator::~Vibrator() {
    {
        std::lock_guard<std::mutex> lock(mCbMutex);
        mCbStop = true;
        mCbPending = false;
        mCbTarget.reset();
    }
    mCbCv.notify_all();
    if (mCbThread.joinable()) {
        mCbThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(mIoMutex);
        stopLocked();
        if (mInputFd >= 0) {
            close(mInputFd);
            mInputFd = -1;
        }
    }

    if (mMixer != nullptr) {
        mixer_close(mMixer);
        mMixer = nullptr;
    }
}

bool Vibrator::openCirrusInputDevice() {
    DIR* dir = opendir(kInputDir);
    if (dir == nullptr) {
        LOG(ERROR) << "Cannot open " << kInputDir << ": " << strerror(errno);
        return false;
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::strncmp(entry->d_name, "event", 5) != 0) {
            continue;
        }

        std::string devPath = std::string(kInputDir) + "/" + entry->d_name;
        int fd = open(devPath.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        char name[128] = {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
            if (containsCaseInsensitive(name, kCirrusDeviceName)) {
                mInputFd = fd;
                LOG(INFO) << "Opened Cirrus input device " << devPath << " (" << name << ")";
                closedir(dir);
                return true;
            }
        }
        close(fd);
    }

    closedir(dir);
    return false;
}

bool Vibrator::findCalibrationSysfsPath(std::string* outPath) const {
    DIR* dir = opendir(kSysInputDir);
    if (dir == nullptr) {
        return false;
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::strncmp(entry->d_name, "input", 5) != 0) {
            continue;
        }

        std::string inputBase = std::string(kSysInputDir) + "/" + entry->d_name;
        std::string name;
        if (!::android::base::ReadFileToString(inputBase + "/name", &name)) {
            continue;
        }
        if (!containsCaseInsensitive(name, kCirrusDeviceName)) {
            continue;
        }

        std::string calDir = inputBase + "/calibration";
        if (access(calDir.c_str(), F_OK) == 0) {
            *outPath = calDir;
            closedir(dir);
            return true;
        }
    }

    closedir(dir);
    return false;
}

void Vibrator::loadCalibrationData() {
    int32_t calZ = 0;
    int32_t calF0 = 0;
    bool hasZ = readCalValue(kCalZPath, &calZ);
    bool hasF0 = readCalValue(kCalF0Path, &calF0);

    if (!hasZ && !hasF0) {
        LOG(INFO) << "No persisted Cirrus calibration files found; using kernel defaults";
        return;
    }

    std::string calDir;
    if (!findCalibrationSysfsPath(&calDir)) {
        LOG(WARNING) << "Cirrus calibration sysfs path not found";
        return;
    }

    if (hasZ) {
        writeHexSysfs(calDir + "/redc_stored", calZ);
    }
    if (hasF0) {
        writeHexSysfs(calDir + "/f0_stored", calF0);
    }
    LOG(INFO) << "Applied Cirrus calibration from " << calDir << " (redc=" << std::hex << calZ
              << ", f0=" << calF0 << ")" << std::dec;
}

void Vibrator::loadWaveformConfig() {
    std::string xml;
    if (!::android::base::ReadFileToString(kWaveformConfPath, &xml)) {
        LOG(INFO) << kWaveformConfPath << " not present, using defaults (long_vib_id="
                  << mLongVibId << ")";
        return;
    }

    std::string block;
    if (extractTagContent(xml, "long_vib_id", 0, &block, nullptr)) {
        std::string data;
        if (extractTagContent(block, "data", 0, &data, nullptr)) {
            std::string trimmed = ::android::base::Trim(data);
            char* endPtr = nullptr;
            long val = std::strtol(trimmed.c_str(), &endPtr, 10);
            if (endPtr != trimmed.c_str() && *endPtr == '\0' && val >= 0) {
                mLongVibId = static_cast<int32_t>(val);
            }
        }
    }

    if (extractTagContent(xml, "no_dvl", 0, &block, nullptr)) {
        std::string data;
        if (extractTagContent(block, "data", 0, &data, nullptr)) {
            parseCommaSeparatedInts(data, &mNoDvlIds);
        }
    }

    if (extractTagContent(xml, "no_svc", 0, &block, nullptr)) {
        std::string data;
        if (extractTagContent(block, "data", 0, &data, nullptr)) {
            parseCommaSeparatedInts(data, &mNoSvcIds);
        }
    }

    if (extractTagContent(xml, "waveform_id_mapping", 0, &block, nullptr)) {
        size_t pos = 0;
        std::string keyStr;
        std::string valStr;
        while (extractTagContent(block, "key", pos, &keyStr, &pos) &&
               extractTagContent(block, "value", pos, &valStr, &pos)) {
            std::string kTrim = ::android::base::Trim(keyStr);
            std::string vTrim = ::android::base::Trim(valStr);
            char* kEnd = nullptr;
            char* vEnd = nullptr;
            long k = std::strtol(kTrim.c_str(), &kEnd, 10);
            long v = std::strtol(vTrim.c_str(), &vEnd, 10);
            if (kEnd != kTrim.c_str() && *kEnd == '\0' && vEnd != vTrim.c_str() &&
                *vEnd == '\0') {
                mEffectIdMap[static_cast<int32_t>(k)] = static_cast<int32_t>(v);
            }
        }
    }

    LOG(INFO) << "Loaded " << kWaveformConfPath << " (long_vib_id=" << mLongVibId
              << ", mappings=" << mEffectIdMap.size() << ", no_dvl=" << mNoDvlIds.size()
              << ", no_svc=" << mNoSvcIds.size() << ")";
}

void Vibrator::initMixer() {
    for (unsigned int card = 0; card < 8; ++card) {
        struct mixer* m = mixer_open(card);
        if (m == nullptr) {
            continue;
        }
        if (mixer_get_ctl_by_name(m, "Haptics Source") != nullptr ||
            mixer_get_ctl_by_name(m, "SVC Algo Enable") != nullptr ||
            mixer_get_ctl_by_name(m, "DVL Algo Enable") != nullptr) {
            mMixer = m;
            LOG(INFO) << "Opened CS40L26 ALSA mixer on sound card " << card;
            return;
        }
        mixer_close(m);
    }
    LOG(WARNING) << "CS40L26 ALSA mixer controls not found; skipping DSP mixer toggles";
}

void Vibrator::setMixerControl(const char* name, int value) {
    if (mMixer == nullptr) {
        return;
    }
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(mMixer, name);
    if (ctl == nullptr) {
        return;
    }
    if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
        const char* enumVal = (value == 0) ? "Off" : "PCM";
        if (mixer_ctl_set_enum_by_string(ctl, enumVal) != 0) {
            LOG(WARNING) << "Failed to set enum mixer control '" << name << "' to " << enumVal;
        }
        return;
    }
    if (mixer_ctl_set_value(ctl, 0, value) != 0) {
        LOG(WARNING) << "Failed to set mixer control '" << name << "' to " << value;
    }
}

void Vibrator::setMixerControlsForEffect(int32_t effectId) {
    if (mMixer == nullptr) {
        return;
    }
    const int dvlEnable = (mNoDvlIds.count(effectId) > 0) ? 0 : 1;
    const int svcEnable = (mNoSvcIds.count(effectId) > 0) ? 0 : 1;
    setMixerControl("DVL Algo Enable", dvlEnable);
    setMixerControl("SVC Algo Enable", svcEnable);
    setMixerControl("Haptics Source", 0);
    setMixerControl("Haptics Source", 1);
}

bool Vibrator::setGainPercentLocked(int32_t gainPct) {
    if (mInputFd < 0) {
        return false;
    }
    int32_t clamped = std::clamp(gainPct, 0, kMaxGainPct);
    int rc = writeInputEvent(mInputFd, EV_FF, FF_GAIN, clamped);
    if (rc != 0) {
        LOG(ERROR) << "Failed to write FF_GAIN=" << clamped << ": " << strerror(-rc);
        return false;
    }
    return true;
}

void Vibrator::stopLocked() {
    if (mInputFd < 0 || mActiveEffectId < 0) {
        return;
    }

    writeInputEvent(mInputFd, EV_FF, static_cast<uint16_t>(mActiveEffectId), 0);
    if (TEMP_FAILURE_RETRY(ioctl(mInputFd, EVIOCRMFF, static_cast<int>(mActiveEffectId))) < 0) {
        LOG(WARNING) << "ioctl EVIOCRMFF(" << mActiveEffectId << ") failed: " << strerror(errno);
    }
    mActiveEffectId = -1;
}

bool Vibrator::uploadAndPlayLocked(uint16_t effectIndex, uint16_t durationMs) {
    if (mInputFd < 0) {
        return false;
    }

    stopLocked();

    int16_t customData[2] = {
            static_cast<int16_t>(kCs40l26RamBankId),
            static_cast<int16_t>(effectIndex),
    };

    struct ff_effect effect{};
    effect.type = FF_PERIODIC;
    effect.id = -1;
    effect.direction = 0;
    effect.replay.length = durationMs;
    effect.u.periodic.waveform = FF_CUSTOM;
    effect.u.periodic.custom_len = 2;
    effect.u.periodic.custom_data = customData;

    if (TEMP_FAILURE_RETRY(ioctl(mInputFd, EVIOCSFF, &effect)) < 0) {
        LOG(ERROR) << "ioctl EVIOCSFF failed (index=" << effectIndex
                   << ", duration=" << durationMs << "): " << strerror(errno);
        return false;
    }

    mActiveEffectId = static_cast<int16_t>(effect.id);

    int rc = writeInputEvent(mInputFd, EV_FF, static_cast<uint16_t>(effect.id), 1);
    if (rc != 0) {
        LOG(ERROR) << "Failed to trigger EV_FF playback: " << strerror(-rc);
        stopLocked();
        return false;
    }

    return true;
}

void Vibrator::scheduleCallback(int32_t delayMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    std::lock_guard<std::mutex> lock(mCbMutex);
    ++mCbGeneration;
    if (callback == nullptr) {
        mCbPending = false;
        mCbTarget.reset();
        return;
    }
    mCbPending = true;
    mCbDelayMs = std::max<int32_t>(delayMs, 0);
    mCbTarget = callback;
    mCbCv.notify_all();
}

void Vibrator::cancelCallback() {
    std::lock_guard<std::mutex> lock(mCbMutex);
    ++mCbGeneration;
    mCbPending = false;
    mCbTarget.reset();
    mCbCv.notify_all();
}

void Vibrator::callbackLoop() {
    std::unique_lock<std::mutex> lock(mCbMutex);
    while (!mCbStop) {
        mCbCv.wait(lock, [this]() { return mCbStop || mCbPending; });
        if (mCbStop) {
            break;
        }

        const uint64_t gen = mCbGeneration;
        const int32_t delayMs = mCbDelayMs;
        std::shared_ptr<IVibratorCallback> cb = mCbTarget;
        mCbPending = false;
        mCbTarget.reset();

        bool cancelled = mCbCv.wait_for(
                lock, std::chrono::milliseconds(delayMs),
                [this, gen]() { return mCbStop || mCbGeneration != gen; });
        if (mCbStop || cancelled || cb == nullptr) {
            continue;
        }

        lock.unlock();
        cb->onComplete();
        lock.lock();
    }
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_AMPLITUDE_CONTROL;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    cancelCallback();
    std::lock_guard<std::mutex> lock(mIoMutex);
    stopLocked();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs <= 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    const uint16_t clampedMs =
            static_cast<uint16_t>(std::min<int32_t>(timeoutMs, UINT16_MAX));

    setMixerControlsForEffect(mLongVibId);

    {
        std::lock_guard<std::mutex> lock(mIoMutex);
        if (mInputFd < 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        setGainPercentLocked(kMaxGainPct);
        if (!uploadAndPlayLocked(static_cast<uint16_t>(mLongVibId), clampedMs)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
    }

    scheduleCallback(timeoutMs, callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    const EffectSpec* spec = findEffectSpec(effect);
    if (spec == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    int32_t mappedId = spec->effectId;
    auto it = mEffectIdMap.find(mappedId);
    if (it != mEffectIdMap.end()) {
        mappedId = it->second;
    }

    const float amp = strengthToAmplitude(strength);
    const int32_t gainPct = static_cast<int32_t>(
            std::lround(kMinAmplitudePct + amp * (kMaxGainPct - kMinAmplitudePct)));

    setMixerControlsForEffect(mappedId);

    {
        std::lock_guard<std::mutex> lock(mIoMutex);
        if (mInputFd < 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        setGainPercentLocked(gainPct);
        if (!uploadAndPlayLocked(static_cast<uint16_t>(mappedId), 0)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
    }

    *_aidl_return = spec->durationMs;
    scheduleCallback(spec->durationMs, callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    _aidl_return->clear();
    _aidl_return->reserve(sizeof(kSupportedEffects) / sizeof(kSupportedEffects[0]));
    for (const auto& spec : kSupportedEffects) {
        _aidl_return->push_back(spec.effect);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f || std::isnan(amplitude)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    const int32_t gainPct = static_cast<int32_t>(
            std::lround(kMinAmplitudePct + amplitude * (kMaxGainPct - kMinAmplitudePct)));

    std::lock_guard<std::mutex> lock(mIoMutex);
    if (!setGainPercentLocked(gainPct)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool /*enabled*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(
        std::vector<CompositePrimitive>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive /*primitive*/,
                                                  int32_t* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& /*composite*/,
                                     const std::shared_ptr<IVibratorCallback>& /*callback*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t /*id*/, Effect /*effect*/,
                                            EffectStrength /*strength*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t /*id*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* /*resonantFreqHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getQFactor(float* /*qFactor*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* /*freqResolutionHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* /*freqMinimumHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* /*durationMs*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* /*maxSize*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* /*supported*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& /*composite*/,
                                         const std::shared_ptr<IVibratorCallback>& /*callback*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
