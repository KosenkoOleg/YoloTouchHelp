// touch_core.cpp — Core touch injection logic (Patched for RedMagic Astra & Scorpion 2)

#include "touch_core.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <vector>

#ifdef ANDROID
#include <android/log.h>
#define LOG_TAG "TouchCore"
#define LOGD(...) android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, VA_ARGS__)
#define LOGE(...) android_log_print(ANDROID_LOG_ERROR, LOG_TAG, VA_ARGS__)
#else
#define LOGD(...) do { fprintf(stderr, "D/" LOG_TAG ": " VA_ARGS); fputc('\n', stderr); } while(0)
#define LOGE(...) do { fprintf(stderr, "E/" LOG_TAG ": " VA_ARGS); fputc('\n', stderr); } while(0)
#endif

static constexpr int maxE = 5;
static constexpr int maxF = 10;

struct Vec2 {
    float x = 0.0f, y = 0.0f;
    Vec2() = default;
    Vec2(float px, float py) : x(px), y(py) {}
};

struct TouchObj {
    Vec2 pos{};
    int id = 0;
    bool isDown = false;
};

struct Device {
    int fd = 0;
    float s2tx = 1.0f;
    float s2ty = 1.0f;
    input_absinfo absX{};
    input_absinfo absY{};
    TouchObj fingers[maxF]{};
};

struct Zone {
    int l = 0, t = 0, r = 0, b = 0;
    volatile int finger_inside = 0;
};

struct InputBuffer {
    input_event event[512]{};
};

static std::vector<Device> g_devices;
static std::array<std::array<bool, maxF>, maxE> g_uploadedFingerDown{};
static InputBuffer g_inputBuffer{};
static Vec2 g_touchScale{1.0f, 1.0f};
static Vec2 g_screenSize{};
static std::mutex g_mutex;
static int g_outputFd = 0;
static bool g_initialized = false;
static bool g_prevHasActiveFinger = false;

static int g_screen_w = 0, g_screen_h = 0;
static int g_rotation = 0;

static Zone g_trigger_zone;
static Zone g_ads_zone;
static Zone g_fire_zone;
static Zone g_joystick_zone;

static void genRandomString(char* str, int len) {
    srand(static_cast<unsigned>(time(nullptr)) + len);
    for (int i = 0; i < len - 1; ++i) {
        int flag = rand() % 3;
        if (flag == 0)      str[i] = static_cast<char>('A' + rand() % 26);
        else if (flag == 1) str[i] = static_cast<char>('a' + rand() % 26);
        else                str[i] = static_cast<char>('0' + rand() % 10);
    }
    str[len - 1] = '\0';
}

static void pushEvent(int& count, unsigned short type, unsigned short code, int value) {
    if (count >= static_cast<int>(std::size(g_inputBuffer.event))) return;
    g_inputBuffer.event[count].type = type;
    g_inputBuffer.event[count].code = code;
    g_inputBuffer.event[count].value = value;
    ++count;
}

static int normalizeRotation(int rotation) {
    int normalized = rotation % 4;
    if (normalized < 0) normalized += 4;
    return normalized;
}

static void screenToTouch(int sx, int sy, float& tx, float& ty) {
    float px = static_cast<float>(sx);
    float py = static_cast<float>(sy);
    switch (normalizeRotation(g_rotation)) {
    case 1:
        px = static_cast<float>(g_screen_h - sy);
        py = static_cast<float>(sx);
        break;
    case 2:
        px = static_cast<float>(g_screen_w - sx);
        py = static_cast<float>(g_screen_h - sy);
        break;
    case 3:
        px = static_cast<float>(sy);
        py = static_cast<float>(g_screen_w - sx);
        break;
    default:
        break;
    }
    tx = px * g_touchScale.x;
    ty = py * g_touchScale.y;
}

static void upload() {
    if (g_outputFd <= 0 || g_devices.empty()) return;
    int count = 0;
    bool hasActiveFinger = false;

    for (int fi = 0; fi < maxF; ++fi) {
        const TouchObj& finger = g_devices[0].fingers[fi];
        bool wasUploaded = g_uploadedFingerDown[0][fi];

        if (finger.isDown) {
hasActiveFinger = true;
            pushEvent(count, EV_ABS, ABS_MT_SLOT, fi);
            if (!wasUploaded) {
                pushEvent(count, EV_ABS, ABS_MT_TRACKING_ID, finger.id);
            }
            pushEvent(count, EV_ABS, ABS_MT_POSITION_X, static_cast<int>(finger.pos.x));
            pushEvent(count, EV_ABS, ABS_MT_POSITION_Y, static_cast<int>(finger.pos.y));
            g_uploadedFingerDown[0][fi] = true;
        } else if (wasUploaded) {
            pushEvent(count, EV_ABS, ABS_MT_SLOT, fi);
            pushEvent(count, EV_ABS, ABS_MT_TRACKING_ID, -1);
            g_uploadedFingerDown[0][fi] = false;
        }
    }

    if (hasActiveFinger != g_prevHasActiveFinger) {
        pushEvent(count, EV_KEY, BTN_TOUCH, hasActiveFinger ? 1 : 0);
        g_prevHasActiveFinger = hasActiveFinger;
    }

    if (count > 0) {
        pushEvent(count, EV_SYN, SYN_REPORT, 0);
        write(g_outputFd, g_inputBuffer.event, sizeof(input_event) * count);
    }
}

static bool checkDeviceIsTouch(int fd) {
    uint8_t* bits = nullptr;
    ssize_t bitsSize = 0;
    int res = 0;
    bool hasSlot = false, hasX = false, hasY = false;
    input_absinfo abs{};
    while (true) {
        res = ioctl(fd, EVIOCGBIT(EV_ABS, bitsSize), bits);
        if (res < bitsSize) break;
        bitsSize = res + 16;
        bits = static_cast<uint8_t*>(realloc(bits, bitsSize * 2));
    }
    for (int j = 0; j < res; ++j) {
        for (int k = 0; k < 8; ++k) {
            int code = j * 8 + k;
            if ((bits[j] & (1 << k)) && ioctl(fd, EVIOCGABS(code), &abs) == 0) {
                if (code == ABS_MT_SLOT) hasSlot = true;
                if (code == ABS_MT_POSITION_X) hasX = true;
                if (code == ABS_MT_POSITION_Y) hasY = true;
            }
        }
    }
    free(bits);
    return hasSlot && hasX && hasY;
}

static bool createUinputDevice(int screenX, int screenY) {
    uinput_user_dev uiDev{};
    g_outputFd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (g_outputFd <= 0) {
        LOGE("open /dev/uinput failed");
        return false;
    }

    char randomName[16]{};
    genRandomString(randomName, sizeof(randomName));
    strncpy(uiDev.name, randomName, UINPUT_MAX_NAME_SIZE);
    uiDev.id.bustype = BUS_VIRTUAL;
    uiDev.id.vendor = 0x18d1;
    uiDev.id.product = 0x4ee7;
    uiDev.id.version = 1;

    ioctl(g_outputFd, UI_SET_EVBIT, EV_ABS);
    ioctl(g_outputFd, UI_SET_ABSBIT, ABS_MT_SLOT);
    ioctl(g_outputFd, UI_SET_ABSBIT, ABS_MT_POSITION_X);
    ioctl(g_outputFd, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
    ioctl(g_outputFd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
    ioctl(g_outputFd, UI_SET_EVBIT, EV_SYN);
    ioctl(g_outputFd, UI_SET_EVBIT, EV_KEY);
    ioctl(g_outputFd, UI_SET_KEYBIT, BTN_TOUCH);

    char randomPhys[16]{};
    genRandomString(randomPhys, sizeof(randomPhys));
    ioctl(g_outputFd, UI_SET_PHYS, randomPhys);

    uiDev.absmin[ABS_MT_SLOT] = 0;
    uiDev.absmax[ABS_MT_SLOT] = maxF - 1;
    uiDev.absmin[ABS_MT_POSITION_X] = 0;
    uiDev.absmax[ABS_MT_POSITION_X] = screenX;
    uiDev.absmin[ABS_MT_POSITION_Y] = 0;
    uiDev.absmax[ABS_MT_POSITION_Y] = screenY;
    uiDev.absmin[ABS_MT_TRACKING_ID] = 0;
    uiDev.absmax[ABS_MT_TRACKING_ID] = 65535;
    write(g_outputFd, &uiDev, sizeof(uiDev));

    if (ioctl(g_outputFd, UI_DEV_CREATE)) {
        LOGE("UI_DEV_CREATE failed");
        close(g_outputFd);
        g_outputFd = 0;
        return false;
    }
    return true;
}

static void closeTouchLocked() {
    if (!g_initialized) return;
    for (auto& device : g_devices) {
        if (device.fd > 0) close(device.fd);
        device.fd = 0;
    }
    if (g_outputFd > 0) {
        ioctl(g_outputFd, UI_DEV_DESTROY);
        close(g_outputFd);
        g_outputFd = 0;
    }
    memset(g_inputBuffer.event, 0, sizeof(g_inputBuffer.event));
    g_uploadedFingerDown = {};
    g_prevHasActiveFinger = false;
    g_initialized = false;
    g_devices.clear();
}
bool touch_init(int screenW, int screenH) {
    if (screenW <= 0 || screenH <= 0) return false;
    std::lock_guard<std::mutex> guard(g_mutex);
    closeTouchLocked();

    Vec2 size(static_cast<float>(screenW), static_cast<float>(screenH));
    g_screenSize = size.x < size.y ? size : Vec2(size.y, size.x);
    g_screen_w = screenW;
    g_screen_h = screenH;

    int touchMaxX = static_cast<int>(g_screenSize.x) - 1;
    int touchMaxY = static_cast<int>(g_screenSize.y) - 1;

    DIR* dir = opendir("/dev/input/");
    if (dir) {
        dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (!strstr(entry->d_name, "event")) continue;
            char path[128];
            snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
            int fd = open(path, O_RDONLY);
            if (fd < 0) continue;
            if (checkDeviceIsTouch(fd)) {
                Device device{};
                if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &device.absX) == 0 &&
                    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &device.absY) == 0) {
                    touchMaxX = device.absX.maximum;
                    touchMaxY = device.absY.maximum;
                    if (touchMaxX > touchMaxY) std::swap(touchMaxX, touchMaxY);
                    close(fd);
                    break;
                }
            }
            close(fd);
        }
        closedir(dir);
    }

    Device virtualDev{};
    virtualDev.absX.maximum = touchMaxX;
    virtualDev.absY.maximum = touchMaxY;
    g_devices.push_back(virtualDev);

    if (!createUinputDevice(touchMaxX, touchMaxY)) {
        closeTouchLocked();
        return false;
    }

    g_touchScale.x = static_cast<float>(touchMaxX) / std::max(1.0f, g_screenSize.x);
    g_touchScale.y = static_cast<float>(touchMaxY) / std::max(1.0f, g_screenSize.y);
    g_initialized = true;
    LOGD("touch ready scale=%.3f,%.3f", g_touchScale.x, g_touchScale.y);
    return true;
}

void touch_close(void) {
    std::lock_guard<std::mutex> guard(g_mutex);
    closeTouchLocked();
}

bool touch_is_initialized(void) { return g_initialized; }
int  touch_get_output_fd(void)   { return g_outputFd; }
void touch_start_readers(void) {}
void touch_stop_readers(void)  {}
void touch_set_screen_params(int w, int h, int rotation) {
g_screen_w = w;
g_screen_h = h;
g_rotation = normalizeRotation(rotation);
}
void touch_down(int slot, int id, int screenX, int screenY) {
std::lock_guard<std::mutex> guard(g_mutex);
if (!g_initialized || g_devices.empty()) return;
int safeSlot = std::clamp(slot, 0, maxF - 1);
float tx, ty;
screenToTouch(screenX, screenY, tx, ty);
g_devices[0].fingers[safeSlot].id = id;
g_devices[0].fingers[safeSlot].pos = Vec2(tx, ty);
g_devices[0].fingers[safeSlot].isDown = true;
upload();
}
void touch_move(int slot, int screenX, int screenY) {
std::lock_guard<std::mutex> guard(g_mutex);
if (!g_initialized || g_devices.empty()) return;
int safeSlot = std::clamp(slot, 0, maxF - 1);
float tx, ty;
screenToTouch(screenX, screenY, tx, ty);
g_devices[0].fingers[safeSlot].pos = Vec2(tx, ty);
upload();
}
void touch_up(int slot) {
std::lock_guard<std::mutex> guard(g_mutex);
if (!g_initialized || g_devices.empty()) return;
int safeSlot = std::clamp(slot, 0, maxF - 1);
g_devices[0].fingers[safeSlot].isDown = false;
upload();
}
void touch_set_trigger_zone(int l, int t, int r, int b)  { g_trigger_zone = {l, t, r, b, 0}; }
void touch_set_ads_zone(int l, int t, int r, int b)      { g_ads_zone = {l, t, r, b, 0}; }
void touch_set_fire_zone(int l, int t, int r, int b)     { g_fire_zone = {l, t, r, b, 0}; }
void touch_set_joystick_zone(int l, int t, int r, int b) { g_joystick_zone = {l, t, r, b, 0}; }
bool touch_is_finger_in_trigger_zone(void)  { return false; }
bool touch_is_finger_in_ads_zone(void)      { return false; }
bool touch_is_finger_in_fire_zone(void)     { return false; }
bool touch_is_finger_in_joystick_zone(void) { return false; }
bool touch_lift_joystick_finger(void)       { return false; }
