// SPDX-License-Identifier: GPL-2.0-or-later
// The camera capture backend on Android (the counterpart of ps4_camera_capture.m): the NDK camera
// API with an AImageReader. The camera's YUV_420_888 frames are cropped to the console camera's
// 16:10 shape and scaled to CAMERA_FRAME_WIDTH x CAMERA_FRAME_HEIGHT as YUY2 (Y0 U Y1 V), as
// shadPS4's SDL camera delivers them. Frames are not rotated or mirrored.

#if defined(__ANDROID__)

#include <android/log.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ps4_android_ui.h"
#include "ps4_camera.h"

#define LOG_TAG "ps4recomp"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

#define FRAME_BYTES ((size_t)CAMERA_FRAME_WIDTH * CAMERA_FRAME_HEIGHT * 2)

// mutex guards the open and close of the camera; frame_mutex guards the frame. They are separate
// because closing the device and the reader waits for a running image callback, which needs the
// frame mutex.
static struct {
    pthread_mutex_t mutex;
    pthread_mutex_t frame_mutex;
    ACameraManager *manager;
    ACameraDevice *device;
    ACameraCaptureSession *session;
    AImageReader *reader;
    ACaptureSessionOutputContainer *outputs;
    ACaptureSessionOutput *output;
    ACameraOutputTarget *target;
    ACaptureRequest *request;
    uint8_t *frame; // the newest converted frame
    bool have;      // frame has not been taken yet
} g = {.mutex = PTHREAD_MUTEX_INITIALIZER, .frame_mutex = PTHREAD_MUTEX_INITIALIZER};

static ACameraManager *manager(void) {
    if (!g.manager) g.manager = ACameraManager_create();
    return g.manager;
}

int32_t ps4_camera_capture_device_count(void) {
    pthread_mutex_lock(&g.mutex);
    int32_t n = 0;
    ACameraManager *m = manager();
    ACameraIdList *list = NULL;
    if (m && ACameraManager_getCameraIdList(m, &list) == ACAMERA_OK) {
        n = list->numCameras;
        ACameraManager_deleteCameraIdList(list);
    }
    pthread_mutex_unlock(&g.mutex);
    return n;
}

// ---- Frames ---------------------------------------------------------------------------------------

typedef struct {
    const uint8_t *data;
    int32_t row, pixel;
} Plane;

static bool get_plane(AImage *image, int index, Plane *p) {
    int len = 0;
    return AImage_getPlaneData(image, index, (uint8_t **)&p->data, &len) == AMEDIA_OK &&
           AImage_getPlaneRowStride(image, index, &p->row) == AMEDIA_OK &&
           AImage_getPlanePixelStride(image, index, &p->pixel) == AMEDIA_OK;
}

// Crops the image to 16:10, scales it to the frame size (nearest neighbour) and packs YUY2. The
// chroma of a pixel pair is that of its first pixel.
static void convert(const Plane *y, const Plane *u, const Plane *v, int32_t w, int32_t h, uint8_t *out) {
    int32_t cw = w, ch = h, cx = 0, cy = 0;
    if ((int64_t)w * CAMERA_FRAME_HEIGHT > (int64_t)h * CAMERA_FRAME_WIDTH) {
        cw = (int32_t)((int64_t)h * CAMERA_FRAME_WIDTH / CAMERA_FRAME_HEIGHT);
        cx = (w - cw) / 2;
    } else {
        ch = (int32_t)((int64_t)w * CAMERA_FRAME_HEIGHT / CAMERA_FRAME_WIDTH);
        cy = (h - ch) / 2;
    }
    for (int32_t oy = 0; oy < CAMERA_FRAME_HEIGHT; oy++) {
        const int32_t sy = cy + (int32_t)((int64_t)oy * ch / CAMERA_FRAME_HEIGHT);
        const uint8_t *yrow = y->data + (size_t)sy * y->row;
        const uint8_t *urow = u->data + (size_t)(sy / 2) * u->row;
        const uint8_t *vrow = v->data + (size_t)(sy / 2) * v->row;
        uint8_t *dst = out + (size_t)oy * CAMERA_FRAME_WIDTH * 2;
        for (int32_t ox = 0; ox < CAMERA_FRAME_WIDTH; ox += 2) {
            const int32_t sx0 = cx + (int32_t)((int64_t)ox * cw / CAMERA_FRAME_WIDTH);
            const int32_t sx1 = cx + (int32_t)((int64_t)(ox + 1) * cw / CAMERA_FRAME_WIDTH);
            dst[0] = yrow[(size_t)sx0 * y->pixel];
            dst[1] = urow[(size_t)(sx0 / 2) * u->pixel];
            dst[2] = yrow[(size_t)sx1 * y->pixel];
            dst[3] = vrow[(size_t)(sx0 / 2) * v->pixel];
            dst += 4;
        }
    }
}

static void on_image(void *context, AImageReader *reader) {
    (void)context;
    AImage *image = NULL;
    if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || !image) return;
    int32_t w = 0, h = 0;
    Plane y, u, v;
    if (AImage_getWidth(image, &w) == AMEDIA_OK && AImage_getHeight(image, &h) == AMEDIA_OK && w > 1 && h > 1 &&
        get_plane(image, 0, &y) && get_plane(image, 1, &u) && get_plane(image, 2, &v)) {
        pthread_mutex_lock(&g.frame_mutex);
        if (g.frame) {
            convert(&y, &u, &v, w, h, g.frame);
            g.have = true;
        }
        pthread_mutex_unlock(&g.frame_mutex);
    }
    AImage_delete(image);
}

// ---- Open and close ---------------------------------------------------------------------------------

static void on_disconnected(void *context, ACameraDevice *device) {
    (void)context;
    (void)device;
    LOGE("the camera was disconnected");
}

static void on_error(void *context, ACameraDevice *device, int error) {
    (void)context;
    (void)device;
    LOGE("camera error %d", error);
}

static void on_session_closed(void *context, ACameraCaptureSession *session) { (void)context; (void)session; }
static void on_session_ready(void *context, ACameraCaptureSession *session) { (void)context; (void)session; }
static void on_session_active(void *context, ACameraCaptureSession *session) { (void)context; (void)session; }

// The smallest YUV_420_888 size that covers the frame, else the largest one. False when the camera
// has none.
static bool pick_size(ACameraManager *m, const char *id, int32_t *w, int32_t *h) {
    ACameraMetadata *chars = NULL;
    if (ACameraManager_getCameraCharacteristics(m, id, &chars) != ACAMERA_OK) return false;
    ACameraMetadata_const_entry e;
    bool ok = false;
    if (ACameraMetadata_getConstEntry(chars, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) == ACAMERA_OK) {
        int64_t best_cover = 0, best_any = 0;
        int32_t cw = 0, ch = 0, aw = 0, ah = 0;
        for (uint32_t i = 0; i + 3 < e.count; i += 4) {
            const int32_t format = e.data.i32[i], sw = e.data.i32[i + 1], sh = e.data.i32[i + 2], input = e.data.i32[i + 3];
            if (format != AIMAGE_FORMAT_YUV_420_888 || input) continue;
            const int64_t area = (int64_t)sw * sh;
            if (area > best_any) {
                best_any = area;
                aw = sw;
                ah = sh;
            }
            if (sw >= CAMERA_FRAME_WIDTH && sh >= CAMERA_FRAME_HEIGHT && (best_cover == 0 || area < best_cover)) {
                best_cover = area;
                cw = sw;
                ch = sh;
            }
        }
        if (best_cover) {
            *w = cw;
            *h = ch;
            ok = true;
        } else if (best_any) {
            *w = aw;
            *h = ah;
            ok = true;
        }
    }
    ACameraMetadata_free(chars);
    return ok;
}

static void close_locked(void) {
    if (g.session) {
        ACameraCaptureSession_stopRepeating(g.session);
        ACameraCaptureSession_close(g.session);
    }
    if (g.request) ACaptureRequest_free(g.request);
    if (g.target) ACameraOutputTarget_free(g.target);
    if (g.outputs) ACaptureSessionOutputContainer_free(g.outputs);
    if (g.output) ACaptureSessionOutput_free(g.output);
    if (g.device) ACameraDevice_close(g.device);
    if (g.reader) AImageReader_delete(g.reader);
    pthread_mutex_lock(&g.frame_mutex);
    free(g.frame);
    g.frame = NULL;
    g.have = false;
    pthread_mutex_unlock(&g.frame_mutex);
    g.session = NULL;
    g.request = NULL;
    g.target = NULL;
    g.outputs = NULL;
    g.output = NULL;
    g.device = NULL;
    g.reader = NULL;
}

bool ps4_camera_capture_open(int32_t index) {
    // The camera needs the runtime permission; the first call only asks for it.
    if (!ps4_android_permission("android.permission.CAMERA")) {
        LOGE("the camera permission is not granted yet");
        return false;
    }
    pthread_mutex_lock(&g.mutex);
    close_locked();
    bool ok = false;
    ACameraManager *m = manager();
    ACameraIdList *list = NULL;
    if (!m || ACameraManager_getCameraIdList(m, &list) != ACAMERA_OK) goto done;
    if (index < 0 || index >= list->numCameras) {
        LOGE("camera %d does not exist (%d cameras)", index, list->numCameras);
        goto done;
    }
    const char *id = list->cameraIds[index];
    int32_t w = 0, h = 0;
    if (!pick_size(m, id, &w, &h)) {
        LOGE("camera %s has no YUV_420_888 output", id);
        goto done;
    }
    pthread_mutex_lock(&g.frame_mutex);
    g.frame = calloc(1, FRAME_BYTES);
    g.have = false;
    pthread_mutex_unlock(&g.frame_mutex);
    if (!g.frame) goto done;
    if (AImageReader_new(w, h, AIMAGE_FORMAT_YUV_420_888, 2, &g.reader) != AMEDIA_OK) goto fail;
    AImageReader_ImageListener listener = {.context = NULL, .onImageAvailable = on_image};
    if (AImageReader_setImageListener(g.reader, &listener) != AMEDIA_OK) goto fail;
    ANativeWindow *window = NULL;
    if (AImageReader_getWindow(g.reader, &window) != AMEDIA_OK) goto fail;

    ACameraDevice_StateCallbacks device_cbs = {.context = NULL, .onDisconnected = on_disconnected, .onError = on_error};
    if (ACameraManager_openCamera(m, id, &device_cbs, &g.device) != ACAMERA_OK) goto fail;
    if (ACaptureSessionOutputContainer_create(&g.outputs) != ACAMERA_OK) goto fail;
    if (ACaptureSessionOutput_create(window, &g.output) != ACAMERA_OK) goto fail;
    if (ACaptureSessionOutputContainer_add(g.outputs, g.output) != ACAMERA_OK) goto fail;
    ACameraCaptureSession_stateCallbacks session_cbs = {
        .context = NULL, .onClosed = on_session_closed, .onReady = on_session_ready, .onActive = on_session_active};
    if (ACameraDevice_createCaptureSession(g.device, g.outputs, &session_cbs, &g.session) != ACAMERA_OK) goto fail;
    if (ACameraDevice_createCaptureRequest(g.device, TEMPLATE_PREVIEW, &g.request) != ACAMERA_OK) goto fail;
    if (ACameraOutputTarget_create(window, &g.target) != ACAMERA_OK) goto fail;
    if (ACaptureRequest_addTarget(g.request, g.target) != ACAMERA_OK) goto fail;
    if (ACameraCaptureSession_setRepeatingRequest(g.session, NULL, 1, &g.request, NULL) != ACAMERA_OK) goto fail;
    ok = true;
    LOGI("camera %s open, %dx%d", id, w, h);
    goto done;
fail:
    LOGE("camera %d cannot be opened", index);
    close_locked();
done:
    if (list) ACameraManager_deleteCameraIdList(list);
    pthread_mutex_unlock(&g.mutex);
    return ok;
}

bool ps4_camera_capture_acquire(uint8_t *dst) {
    pthread_mutex_lock(&g.frame_mutex);
    const bool have = g.frame && g.have;
    if (have) {
        memcpy(dst, g.frame, FRAME_BYTES);
        g.have = false;
    }
    pthread_mutex_unlock(&g.frame_mutex);
    return have;
}

void ps4_camera_capture_close(void) {
    pthread_mutex_lock(&g.mutex);
    close_locked();
    pthread_mutex_unlock(&g.mutex);
}

#endif // __ANDROID__
