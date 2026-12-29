/*
 * Copyright (C) 2022-2025 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.peridot"

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>

#include <poll.h>
#include <sys/ioctl.h>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <unistd.h>

#include <display/drm/mi_disp.h>
#include <linux/xiaomi_touch.h>

#include "UdfpsHandler.h"

#define COMMAND_NIT 10
#define TARGET_BRIGHTNESS_OFF 0
#define TARGET_BRIGHTNESS_1000NIT 1
#define TARGET_BRIGHTNESS_110NIT 6

#define LOW_BRIGHTNESS_THRESHHOLD 100

#define COMMAND_FOD_PRESS_STATUS 1
#define COMMAND_FOD_PRESS_X 2
#define COMMAND_FOD_PRESS_Y 3
#define PARAM_FOD_PRESSED 1
#define PARAM_FOD_RELEASED 0

#define DISP_FEATURE_PATH "/dev/mi_display/disp_feature"
#define TOUCH_DEV_PATH "/dev/xiaomi-touch"

using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

namespace {

constexpr size_t kDispEventBufSize = 1024;

struct disp_base displayBasePrimary = {
        .flag = 0,
        .disp_id = MI_DISP_PRIMARY,
};

}  // anonymous namespace

class PeridotUdfpsHandler : public UdfpsHandler {
  public:
    ~PeridotUdfpsHandler() override {
        mActive = false;
        if (mEventThread.joinable()) {
            mEventThread.join();
        }
    }

    void init(fingerprint_device_t* device) override {
        mDevice = device;
        disp_fd_ = android::base::unique_fd(open(DISP_FEATURE_PATH, O_RDWR));
        if (!disp_fd_.ok()) {
            PLOG(ERROR) << "failed to open " << DISP_FEATURE_PATH;
        }
        touch_fd_ = android::base::unique_fd(open(TOUCH_DEV_PATH, O_RDWR));
        if (!touch_fd_.ok()) {
            PLOG(ERROR) << "failed to open " << TOUCH_DEV_PATH;
        }

        // Thread to listen for fod ui changes
        mActive = true;
        mEventThread = std::thread([this]() {
            android::base::unique_fd fd(open(DISP_FEATURE_PATH, O_RDWR));
            if (!fd.ok()) {
                PLOG(ERROR) << "failed to open " << DISP_FEATURE_PATH;
                return;
            }

            // Register for FOD events
            struct disp_event_req displayEventRequest = {
                    .base = displayBasePrimary,
                    .type = MI_DISP_EVENT_FOD,
            };
            if (ioctl(fd.get(), MI_DISP_IOCTL_REGISTER_EVENT, &displayEventRequest) < 0) {
                PLOG(ERROR) << "failed to register FOD event";
                return;
            }

            struct pollfd dispEventPoll = {
                    .fd = fd.get(),
                    .events = POLLIN,
                    .revents = 0,
            };

            uint8_t buf[kDispEventBufSize];
            while (mActive) {
                int rc = poll(&dispEventPoll, 1, 100);
                if (rc < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    PLOG(ERROR) << "failed to poll " << DISP_FEATURE_PATH;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
                if (rc == 0) {
                    continue;
                }

                if (dispEventPoll.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    LOG(ERROR) << "display event fd error, revents: " << dispEventPoll.revents;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
                if (!(dispEventPoll.revents & POLLIN)) {
                    continue;
                }

                ssize_t bytesRead = read(fd.get(), buf, sizeof(buf));
                if (bytesRead == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    continue;
                }
                if (bytesRead < 0) {
                    if (errno != EINTR && errno != EAGAIN) {
                        PLOG(ERROR) << "failed to read display event";
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    continue;
                }

                size_t offset = 0;
                bool handled = false;
                while (offset + sizeof(disp_event_resp) + 1 <= static_cast<size_t>(bytesRead)) {
                    disp_event_resp resp{};
                    std::memcpy(&resp.base, buf + offset, sizeof(resp.base));
                    if (resp.base.length < sizeof(disp_event_resp) + 1 ||
                        offset + resp.base.length > static_cast<size_t>(bytesRead)) {
                        LOG(WARNING) << "invalid display event length: " << resp.base.length
                                     << " (bytesRead=" << bytesRead << ")";
                        break;
                    }

                    uint8_t value = buf[offset + sizeof(disp_event_resp)];
                    offset += resp.base.length;

                    if (resp.base.type != MI_DISP_EVENT_FOD) {
                        LOG(ERROR) << "unexpected display event: " << resp.base.type;
                        continue;
                    }

                    handled = true;
                    LOG(DEBUG) << "received data: " << std::bitset<8>(value);

                    bool localHbmUiReady = value & LOCAL_HBM_UI_READY;
                    bool requestLowBrightnessCapture = value & FOD_LOW_BRIGHTNESS_CAPTURE;

                    mDevice->extCmd(mDevice, COMMAND_NIT,
                                    localHbmUiReady
                                            ? (requestLowBrightnessCapture ? TARGET_BRIGHTNESS_110NIT
                                                                           : TARGET_BRIGHTNESS_1000NIT)
                                            : TARGET_BRIGHTNESS_OFF);
                }

                if (!handled) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        });
    }

    void onFingerDown(uint32_t x, uint32_t y, float /*minor*/, float /*major*/) override {
        if (mAuthSuccess) return;
        LOG(DEBUG) << __func__ << " x: " << x << ", y: " << y;

        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, x);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, y);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_PRESSED);

        if (touch_fd_.ok()) {
            // Update fod_finger_state node in case hwmodule polls it
            struct touch_mode_request touchRequest = {
                    .mode = TOUCH_MODE_FOD_FINGER_STATE,
                    .value = 1,
            };
            if (ioctl(touch_fd_.get(), TOUCH_IOC_SET_CUR_VALUE, &touchRequest) < 0) {
                PLOG(ERROR) << "failed to set TOUCH_MODE_FOD_FINGER_STATE=1";
            }
        }

        if (disp_fd_.ok()) {
            // Request HBM
            struct disp_local_hbm_req displayLhbmRequest = {
                    .base = displayBasePrimary,
                    .local_hbm_value = LHBM_TARGET_BRIGHTNESS_WHITE_1000NIT,
            };
            if (ioctl(disp_fd_.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &displayLhbmRequest) < 0) {
                PLOG(ERROR) << "failed to enable local HBM";
            }
        }
    }

    void onFingerUp() override {
        LOG(DEBUG) << __func__;

        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_X, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_Y, 0);
        mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS, PARAM_FOD_RELEASED);

        if (disp_fd_.ok()) {
            // Disable HBM
            struct disp_local_hbm_req displayLhbmRequest = {
                    .base = displayBasePrimary,
                    .local_hbm_value = LHBM_TARGET_BRIGHTNESS_OFF_FINGER_UP,
            };
            if (ioctl(disp_fd_.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &displayLhbmRequest) < 0) {
                PLOG(ERROR) << "failed to disable local HBM";
            }
        }

        if (touch_fd_.ok()) {
            // Update fod_finger_state node in case hwmodule polls it
            struct touch_mode_request touchRequest = {
                    .mode = TOUCH_MODE_FOD_FINGER_STATE,
                    .value = 0,
            };
            if (ioctl(touch_fd_.get(), TOUCH_IOC_SET_CUR_VALUE, &touchRequest) < 0) {
                PLOG(ERROR) << "failed to set TOUCH_MODE_FOD_FINGER_STATE=0";
            }
        }
    }

    void onAcquired(int32_t result, int32_t vendorCode) override {
        LOG(DEBUG) << __func__ << " result: " << result << " vendorCode: " << vendorCode;
        switch (static_cast<AcquiredInfo>(result)) {
            case AcquiredInfo::GOOD:
            case AcquiredInfo::PARTIAL:
            case AcquiredInfo::INSUFFICIENT:
            case AcquiredInfo::SENSOR_DIRTY:
            case AcquiredInfo::TOO_SLOW:
            case AcquiredInfo::TOO_FAST:
            case AcquiredInfo::TOO_DARK:
            case AcquiredInfo::TOO_BRIGHT:
            case AcquiredInfo::IMMOBILE:
            case AcquiredInfo::LIFT_TOO_SOON:
                onFingerUp();
                break;
            default:
                break;
        }
    }

    void onAuthenticationSucceeded() override {
        mAuthSuccess = true;
        onFingerUp();
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            mAuthSuccess = false;
        }).detach();
    }

    void onAuthenticationFailed() override { onFingerUp(); }

  private:
    fingerprint_device_t* mDevice = nullptr;
    android::base::unique_fd disp_fd_;
    android::base::unique_fd touch_fd_;
    std::atomic<bool> mActive{false};
    std::atomic<bool> mAuthSuccess{false};
    std::thread mEventThread;
};

static UdfpsHandler* create() {
    return new PeridotUdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
