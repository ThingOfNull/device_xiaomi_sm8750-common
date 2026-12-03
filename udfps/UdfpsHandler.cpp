/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-FileCopyrightText: Paranoid Android
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.xiaomi_sm8750"

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>

#include "UdfpsHandler.h"

#define COMMAND_FOD_PRESS_STATUS 1
#define COMMAND_FOD_PRESS_X 2
#define COMMAND_FOD_PRESS_Y 3
#define PARAM_FOD_PRESSED 1
#define PARAM_FOD_RELEASED 0
#define QCOM_ACQUIRED_WAIT_FOR_FINGER_UP 201
#define QCOM_ACQUIRED_CAPTURE_COMPLETE 202

using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

namespace {

constexpr char kQcomIntr2Path[] = "/sys/bus/platform/devices/soc:xiaomi_fingerprint/intr2";
constexpr char kFingerdownPath[] = "/sys/bus/platform/devices/soc:xiaomi_fingerprint/fingerdown";
constexpr auto kQcomPostAuthReleaseDelay = std::chrono::milliseconds(500);
constexpr auto kQcomLatchedReleaseGap = std::chrono::milliseconds(20);

void writeSysfsState(const char* path, bool active) {
    const char* value = active ? "1" : "0";
    if (!android::base::WriteStringToFile(value, path)) {
        PLOG(ERROR) << "Failed to write '" << value << "' to " << path;
    }
}

}  // anonymous namespace

class SM8750UdfpsHandler : public UdfpsHandler {
  public:
    ~SM8750UdfpsHandler() override {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mStopThread = true;
            mPendingDeferredUp = false;
        }
        mCv.notify_all();
        if (mDeferredUpThread.joinable()) {
            mDeferredUpThread.join();
        }
    }

    void init(fingerprint_device_t* device) override {
        std::lock_guard<std::mutex> lock(mLock);
        mDevice = device;
        mIsQcomUs = android::base::GetProperty("persist.vendor.sys.fp.vendor", "") == "qcom_us";
        LOG(INFO) << __func__ << ": qcom_us=" << mIsQcomUs;
        if (mIsQcomUs && !mDeferredUpThread.joinable()) {
            mStopThread = false;
            mDeferredUpThread = std::thread(&SM8750UdfpsHandler::deferredUpLoop, this);
        }
    }

    void onFingerDown(uint32_t x, uint32_t y, float /*minor*/, float /*major*/) override {
        std::lock_guard<std::mutex> lock(mLock);
        LOG(DEBUG) << __func__ << "x: " << x << ", y: " << y;
        if (!mDevice || !mDevice->extCmd) {
            LOG(ERROR) << __func__ << ": fingerprint HAL extCmd is unavailable";
            return;
        }
        mPendingDeferredUp = false;
        ++mGeneration;
        mCv.notify_all();

        // If the previous unlock's onPointerUp was dropped by FingerprintProvider (client=null)
        // and the user presses again before the deferred release fires, emit the missed UP first
        // so QFP sees a clean 0->1 DOWN transition instead of treating the touch as MOVE.
        if (mIsQcomUs && mFingerDown) {
            LOG(INFO) << __func__ << ": synthesizing missed UP before new DOWN";
            releaseFingerLocked();
            std::this_thread::sleep_for(kQcomLatchedReleaseGap);
        }

        if (mIsQcomUs) {
            writeSysfsState(kQcomIntr2Path, true);
            writeSysfsState(kFingerdownPath, true);
        }
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, x);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, y);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_PRESSED);
        mFingerDown = true;
    }

    void onFingerUp() override {
        std::lock_guard<std::mutex> lock(mLock);
        LOG(DEBUG) << __func__;
        if (!mDevice || !mDevice->extCmd) {
            LOG(ERROR) << __func__ << ": fingerprint HAL extCmd is unavailable";
            return;
        }
        mPendingDeferredUp = false;
        ++mGeneration;
        mCv.notify_all();
        if (mIsQcomUs && !mFingerDown) {
            return;
        }
        releaseFingerLocked();
    }

    void onAcquired(int32_t result, int32_t vendorCode) override {
        LOG(DEBUG) << __func__ << " result: " << result << " vendorCode: " << vendorCode;
        // Qualcomm 3D Sonic ultrasonic (qcom_us) triggers airImageCaptureV2 immediately on
        // onPointerUp. Synthesizing onFingerUp() on CAPTURE_COMPLETE (~200-250ms before the
        // user physically lifts) causes QFP to calibrate air background with the finger still
        // on the sensor, corrupting enrollment (~75%, info-status -25 -> enrollCancel).
        // Stock mfp-daemon only deasserts intr2/fingerdown on real onPointerUp and cancel.
        if (mIsQcomUs) {
            return;
        }
        if (static_cast<AcquiredInfo>(result) == AcquiredInfo::VENDOR &&
            (vendorCode == QCOM_ACQUIRED_WAIT_FOR_FINGER_UP ||
             vendorCode == QCOM_ACQUIRED_CAPTURE_COMPLETE)) {
            onFingerUp();
        }
    }

    void onAuthenticationSucceeded() override {
        std::lock_guard<std::mutex> lock(mLock);
        // After a successful unlock, FingerprintService tears down the active client before
        // SystemUI delivers onPointerUp, causing FingerprintProvider to drop onPointerUp
        // ("onPointerUp received during client: null"). Without a deferred release, QFP stays
        // latched in finger_state=DOWN with mPendingQdb=1 and ignores the first press on the
        // next unlock attempt as MOVE (status -23). Delaying 500ms lets the user lift first so
        // airImageCaptureV2 still calibrates on bare glass.
        if (!mIsQcomUs || !mFingerDown) {
            return;
        }
        mPendingDeferredUp = true;
        mDeferredUpGeneration = mGeneration;
        mDeferredUpDeadline = std::chrono::steady_clock::now() + kQcomPostAuthReleaseDelay;
        mCv.notify_all();
    }

    void cancel() override {
        std::lock_guard<std::mutex> lock(mLock);
        LOG(INFO) << __func__;
        mPendingDeferredUp = false;
        ++mGeneration;
        mCv.notify_all();
        if (!mDevice || !mDevice->extCmd) {
            LOG(ERROR) << __func__ << ": fingerprint HAL extCmd is unavailable";
            return;
        }
        releaseFingerLocked();
    }

  private:
    void releaseFingerLocked() {
        if (mIsQcomUs) {
            writeSysfsState(kQcomIntr2Path, false);
            writeSysfsState(kFingerdownPath, false);
        }
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_RELEASED);
        mFingerDown = false;
    }

    void deferredUpLoop() {
        std::unique_lock<std::mutex> lock(mLock);
        while (!mStopThread) {
            if (!mPendingDeferredUp) {
                mCv.wait(lock, [this]() { return mStopThread || mPendingDeferredUp; });
                continue;
            }

            const auto deadline = mDeferredUpDeadline;
            const uint64_t targetGen = mDeferredUpGeneration;
            mCv.wait_until(lock, deadline, [this, targetGen]() {
                return mStopThread || !mPendingDeferredUp || mGeneration != targetGen;
            });

            if (mStopThread) {
                break;
            }
            if (mPendingDeferredUp && mGeneration == targetGen &&
                std::chrono::steady_clock::now() >= deadline) {
                mPendingDeferredUp = false;
                if (mFingerDown && mDevice && mDevice->extCmd) {
                    LOG(INFO) << "Deferred UP after auth success (framework dropped onPointerUp)";
                    releaseFingerLocked();
                }
            }
        }
    }

    fingerprint_device_t* mDevice = nullptr;
    bool mIsQcomUs = false;
    bool mFingerDown = false;
    bool mStopThread = false;
    bool mPendingDeferredUp = false;
    uint64_t mGeneration = 0;
    uint64_t mDeferredUpGeneration = 0;
    std::chrono::steady_clock::time_point mDeferredUpDeadline{};
    std::mutex mLock;
    std::condition_variable mCv;
    std::thread mDeferredUpThread;
};

static UdfpsHandler* create() {
    return new SM8750UdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
