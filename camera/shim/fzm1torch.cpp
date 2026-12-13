// fzm1torch: torch support for Android's external camera provider on the FZ-M1 (part of libfzm1camshim.so).
// The rear flash LED (kernel leds-lm3554, /sys/class/leds/white:flash) is switched by init when
// sys.fzm1.torch changes (fzm1.rc). The stock external (USB) camera HAL has no flash at all, so Android's
// Flashlight tile and the torch in camera apps did nothing. This file:
//  1. answers isSetTorchModeSupported with true (cameraserver creates no flash control otherwise),
//  2. replaces the 3.4 device's setTorchMode, which only says OPERATION_NOT_SUPPORTED. The method is internal
//     to camera.device@3.4-external-impl.so, so its slot in the exported device-interface vtable is
//     rewritten, after checking that the slot still points at that stub,
//  3. reports each change to cameraserver through the provider callback (cameraserver keeps the torch state
//     only from these reports). The callback and the device names are taken from the provider's
//     cameraDeviceStatusChange calls on it.
// fzm1camshim.c marks the rear camera as having a flash unit, switches the LED for requests with
// FLASH_MODE_TORCH, and turns it off when a camera is opened (the HAL owns the torch from then on).
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include <android/hardware/camera/provider/2.4/BpHwCameraProviderCallback.h>
#include <android/hardware/camera/provider/2.4/ICameraProvider.h>
#include <android/log.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "fzm1camshim", __VA_ARGS__)

using ::android::sp;
using ::android::hardware::hidl_string;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::camera::common::V1_0::CameraDeviceStatus;
using ::android::hardware::camera::common::V1_0::Status;
using ::android::hardware::camera::common::V1_0::TorchMode;
using ::android::hardware::camera::common::V1_0::TorchModeStatus;
using ::android::hardware::camera::provider::V2_4::BpHwCameraProviderCallback;
using ::android::hardware::camera::provider::V2_4::ICameraProvider;
using ::android::hardware::camera::provider::V2_4::ICameraProviderCallback;

#define TORCH_PROP "sys.fzm1.torch"

extern "C" void fzm1_torch_led(int on) {
    __system_property_set(TORCH_PROP, on ? "1" : "0");
}

extern "C" int fzm1_torch_led_on(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get(TORCH_PROP, v);
    return v[0] == '1';
}

/* ---------- provider callback and device names ---------- */

static std::mutex gLock;
static sp<ICameraProviderCallback> gCallback;
static std::vector<std::string> gDevices;  // present devices, e.g. "device@3.4/external/110"

static long cameraNumber(const std::string& name) {
    size_t p = name.rfind('/');
    return p == std::string::npos ? -1 : strtol(name.c_str() + p + 1, nullptr, 10);
}

// The rear camera is /dev/video10 and the front one /dev/video11 (v4l2loopback video_nr=10,11); the HAL
// numbers them cameraIdOffset + N, so the rear camera is the lower number.
static std::string rearDeviceLocked() {
    std::string best;
    for (const auto& d : gDevices)
        if (best.empty() || cameraNumber(d) < cameraNumber(best)) best = d;
    return best;
}

static void reportTorch(bool on) {
    sp<ICameraProviderCallback> cb;
    std::string name;
    {
        std::lock_guard<std::mutex> l(gLock);
        cb = gCallback;
        name = rearDeviceLocked();
    }
    if (cb == nullptr || name.empty()) {
        LOGI("torch %s: no provider callback yet, state not reported", on ? "on" : "off");
        return;
    }
    Return<void> r = cb->torchModeStatusChange(name, on ? TorchModeStatus::AVAILABLE_ON : TorchModeStatus::AVAILABLE_OFF);
    if (!r.isOk()) LOGI("torch status report for %s failed: %s", name.c_str(), r.description().c_str());
}

namespace android::hardware::camera::provider::V2_4 {
// Replaces the generated proxy method (android.hardware.camera.provider@2.4.so): note the callback and the
// device, then pass the call on.
Return<void> BpHwCameraProviderCallback::cameraDeviceStatusChange(const hidl_string& name, CameraDeviceStatus status) {
    using Fn = Return<void> (BpHwCameraProviderCallback::*)(const hidl_string&, CameraDeviceStatus);
    static Fn real = [] {
        struct { void* ptr; ptrdiff_t adj; } m = {
            dlsym(RTLD_NEXT, "_ZN7android8hardware6camera8provider4V2_426BpHwCameraProviderCallback24"
                             "cameraDeviceStatusChangeERKNS0_11hidl_stringENS1_6common4V1_018CameraDeviceStatusE"),
            0};
        Fn f;
        memcpy(&f, &m, sizeof f);
        return f;
    }();
    {
        std::lock_guard<std::mutex> l(gLock);
        gCallback = this;
        std::string n(name.c_str());
        auto it = std::find(gDevices.begin(), gDevices.end(), n);
        if (status == CameraDeviceStatus::PRESENT && it == gDevices.end()) gDevices.push_back(n);
        if (status == CameraDeviceStatus::NOT_PRESENT && it != gDevices.end()) gDevices.erase(it);
    }
    return (this->*real)(name, status);
}
}  // namespace android::hardware::camera::provider::V2_4

/* ---------- ICameraDevice::setTorchMode (3.4 external device) ---------- */

struct TorchDevice {
    Return<Status> setTorchMode(TorchMode mode);
};

Return<Status> TorchDevice::setTorchMode(TorchMode mode) {
    bool on = mode == TorchMode::ON;
    LOGI("torch %s", on ? "on" : "off");
    fzm1_torch_led(on);
    reportTorch(on);
    return Status::OK;
}

#define TRAMPOLINE_VTABLE \
    "_ZTVN7android8hardware6camera6device4V3_414implementation20ExternalCameraDevice29TrampolineDeviceInterface_3_4E"
// vtable header (virtual base offset, offset to top, RTTI) + IBase (isRemote ... unlinkToDeath: 11 slots)
// + 2 destructors + getResourceCost, getCameraCharacteristics, then setTorchMode
#define SET_TORCH_SLOT (3 + 15)

// The stock method, whatever the compiler made of it, ends with: movl $5,0x18(%eax) (status
// OPERATION_NOT_SUPPORTED in the Return<Status>); movl %ebp,%esp; popl %ebp; retl $4.
static bool isNotSupportedStub(const uint8_t* code) {
    static const uint8_t tail[] = {0xc7, 0x40, 0x18, 0x05, 0x00, 0x00, 0x00, 0x89, 0xec, 0x5d, 0xc2, 0x04, 0x00};
    for (int i = 0; i < 48; i++)
        if (!memcmp(code + i, tail, sizeof tail)) return true;
    return false;
}

// True once the device's setTorchMode is ours; until then the provider keeps saying torch is unsupported.
static bool patchSetTorchMode() {
    static std::once_flag once;
    static bool patched;
    std::call_once(once, [] {
        void** vt = static_cast<void**>(dlsym(RTLD_DEFAULT, TRAMPOLINE_VTABLE));
        if (!vt) {
            LOGI("torch: device vtable not found, torch stays unsupported");
            return;
        }
        void** slot = vt + SET_TORCH_SLOT;
        if (!isNotSupportedStub(static_cast<const uint8_t*>(*slot))) {
            LOGI("torch: unexpected setTorchMode in the device vtable, not patched");
            return;
        }
        auto mine = &TorchDevice::setTorchMode;
        void* fn;
        memcpy(&fn, &mine, sizeof fn);  // Itanium member pointer: {function address, this adjustment 0}
        long pg = sysconf(_SC_PAGESIZE);
        uintptr_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(pg - 1);
        if (mprotect(reinterpret_cast<void*>(page), pg, PROT_READ | PROT_WRITE)) {
            LOGI("torch: mprotect failed, not patched");
            return;
        }
        *slot = fn;
        mprotect(reinterpret_cast<void*>(page), pg, PROT_READ);
        patched = true;
        LOGI("torch: setTorchMode installed");
    });
    return patched;
}

__attribute__((constructor)) static void torchInit() {
    patchSetTorchMode();
}

/* ---------- ICameraProvider::isSetTorchModeSupported ---------- */

namespace android::hardware::camera::provider::V2_4::implementation {
struct ExternalCameraProviderImpl_2_4 {
    Return<void> isSetTorchModeSupported(ICameraProvider::isSetTorchModeSupported_cb _hidl_cb);
};

// Replaces the stock method (android.hardware.camera.provider@2.4-external.so), which says false.
Return<void> ExternalCameraProviderImpl_2_4::isSetTorchModeSupported(ICameraProvider::isSetTorchModeSupported_cb _hidl_cb) {
    _hidl_cb(::android::hardware::camera::common::V1_0::Status::OK, patchSetTorchMode());
    return Void();
}
}  // namespace android::hardware::camera::provider::V2_4::implementation
