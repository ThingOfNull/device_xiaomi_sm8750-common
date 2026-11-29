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

#include <fstream>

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

void writeSysfsState(const char* path, bool active) {
    const char* value = active ? "1" : "0";
    if (!android::base::WriteStringToFile(value, path)) {
        PLOG(ERROR) << "Failed to write '" << value << "' to " << path;
    }
}

}  // anonymous namespace

class SM8750UdfpsHandler : public UdfpsHandler {
  public:
    void init(fingerprint_device_t* device) {
        mDevice = device;
        mIsQcomUs = android::base::GetProperty("persist.vendor.sys.fp.vendor", "") == "qcom_us";
        LOG(INFO) << __func__ << ": qcom_us=" << mIsQcomUs;
    }

    void onFingerDown(uint32_t x, uint32_t y, float /*minor*/, float /*major*/) {
        LOG(DEBUG) << __func__ << "x: " << x << ", y: " << y;
        if (!mDevice || !mDevice->extCmd) {
            LOG(ERROR) << __func__ << ": fingerprint HAL extCmd is unavailable";
            return;
        }
        if (mIsQcomUs) {
            writeSysfsState(kQcomIntr2Path, true);
            writeSysfsState(kFingerdownPath, true);
        }
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, x);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, y);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_PRESSED);
    }

    void onFingerUp() {
        LOG(DEBUG) << __func__;
        if (!mDevice || !mDevice->extCmd) {
            LOG(ERROR) << __func__ << ": fingerprint HAL extCmd is unavailable";
            return;
        }
        if (mIsQcomUs) {
            writeSysfsState(kQcomIntr2Path, false);
            writeSysfsState(kFingerdownPath, false);
        }
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_RELEASED);
    }

    void onAcquired(int32_t result, int32_t vendorCode) {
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

    void cancel() {
        LOG(INFO) << __func__;
        onFingerUp();
    }

  private:
    fingerprint_device_t* mDevice = nullptr;
    bool mIsQcomUs = false;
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
