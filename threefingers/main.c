/*
 * ThreeFingers - Ultra-lightweight 3-finger tap & click middle-click daemon for macOS
 *
 * Directly uses macOS MultitouchSupport.framework (via dlopen) + CoreGraphics + IOKit:
 *  - Zero external frameworks or runtime dependencies
 *  - Zero per-frame heap allocations in the 120Hz touch callback
 *  - Multi-signal palm rejection (ellipse size, edge zone, landing synchrony,
 *    cluster geometry, sticky palm tracking, and typing suppression)
 *  - Supports both 3-finger tap and 3-finger physical click (+ middle-click drag)
 *  - Automatic sleep/wake and external trackpad hot-plug recovery
 */

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>

#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <os/lock.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define APP_VERSION "2.0.2"

/* --------------------------------------------------------------------------
 * Private MultitouchSupport.framework ABI (loaded dynamically via dlopen)
 * -------------------------------------------------------------------------- */

typedef struct {
    float x;
    float y;
} MTPoint;

typedef struct {
    MTPoint position;
    MTPoint velocity;
} MTVector;

typedef enum {
    MTTouchStateNotTracking  = 0,
    MTTouchStateStartInRange = 1,
    MTTouchStateHoverInRange = 2,
    MTTouchStateMakeTouch    = 3,
    MTTouchStateTouching     = 4,
    MTTouchStateBreakTouch   = 5,
    MTTouchStateLingerInRange = 6,
    MTTouchStateOutOfRange   = 7,
} MTTouchState;

typedef struct {
    int32_t  frame;
    double   timestamp;
    int32_t  pathIndex;
    uint32_t state;
    int32_t  fingerID;
    int32_t  handID;
    MTVector normalizedVector;
    float    zTotal;
    int32_t  field9;
    float    angle;
    float    majorAxis;
    float    minorAxis;
    MTVector absoluteVector;
    int32_t  field14;
    int32_t  field15;
    float    zDensity;
} MTTouch;

_Static_assert(sizeof(MTTouch) == 96, "MTTouch layout must be 96 bytes");

typedef void *MTDeviceRef;
typedef int (*MTContactCallbackFunction)(MTDeviceRef device,
                                         MTTouch *touches,
                                         int nTouches,
                                         double timestamp,
                                         int frame);

typedef CFArrayRef (*MTDeviceCreateListFn)(void);
typedef void (*MTRegisterContactFrameCallbackFn)(MTDeviceRef, MTContactCallbackFunction);
typedef void (*MTUnregisterContactFrameCallbackFn)(MTDeviceRef, MTContactCallbackFunction);
typedef void (*MTDeviceStartFn)(MTDeviceRef, int);
typedef void (*MTDeviceStopFn)(MTDeviceRef);
typedef void (*MTDeviceReleaseFn)(MTDeviceRef);

typedef struct {
    void *handle;
    MTDeviceCreateListFn createList;
    MTRegisterContactFrameCallbackFn registerCallback;
    MTUnregisterContactFrameCallbackFn unregisterCallback;
    MTDeviceStartFn start;
    MTDeviceStopFn stop;
    MTDeviceReleaseFn release;
} MultitouchAPI;

static MultitouchAPI g_mt = {0};

/* --------------------------------------------------------------------------
 * Configuration & Tuning Thresholds
 * -------------------------------------------------------------------------- */

typedef struct {
    bool   enable_tap;
    bool   enable_click;
    bool   palm_rejection;
    bool   verbose;
    double max_tap_duration_sec;      /* Max total duration for a 3-finger tap */
    double min_tap_duration_sec;      /* Filter 1-frame electrical glitches */
    double max_landing_spread_tap;    /* Max arrival spread among 3 fingers for tap */
    double max_landing_spread_click;  /* Max arrival spread among 3 fingers for click */
    double max_release_spread_tap;    /* Max liftoff spread among 3 fingers for tap */
    double cooldown_sec;              /* Debounce after firing to prevent double clicks */
    double typing_guard_sec;          /* Suppress touches right after typing */
    float  max_tap_disp;              /* Max per-finger normalized displacement (0..1) */
    float  max_centroid_disp;         /* Max 3-finger centroid displacement (0..1) */
    float  max_cluster_dist;          /* Max pairwise distance between 3 fingers */
    float  palm_major_axis_mm;        /* Definite palm major axis cutoff */
    float  palm_minor_axis_mm;        /* Definite palm minor axis cutoff */
    float  palm_area_mm2;             /* Definite palm ellipse area (major * minor) */
    float  palm_z_total;              /* Definite palm capacitance cutoff */
} Config;

static Config g_cfg = {
    .enable_tap               = true,
    .enable_click             = true,
    .palm_rejection           = true,
    .verbose                  = false,
    .max_tap_duration_sec     = 0.30,
    .min_tap_duration_sec     = 0.008,
    .max_landing_spread_tap   = 0.12,
    .max_landing_spread_click = 0.35,
    .max_release_spread_tap   = 0.12,
    .cooldown_sec             = 0.10,
    .typing_guard_sec         = 0.18,
    .max_tap_disp             = 0.065f,
    .max_centroid_disp        = 0.042f,
    .max_cluster_dist         = 0.72f,
    .palm_major_axis_mm       = 24.0f,
    .palm_minor_axis_mm       = 18.0f,
    .palm_area_mm2            = 380.0f,
    .palm_z_total             = 4.2f,
};

#define MAX_DEVICES       8
#define MAX_TRACKED_PATHS 16
#define TARGET_FINGERS    3
#define CLICK_UP_DELAY_NS (6LL * NSEC_PER_MSEC)

/* --------------------------------------------------------------------------
 * Monotonic Clock & Verbose Logging
 * -------------------------------------------------------------------------- */

static inline double now_monotonic_sec(void) {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9;
}

#define LOG_V(fmt, ...)                                            \
    do {                                                           \
        if (__builtin_expect(g_cfg.verbose, 0)) {                  \
            fprintf(stderr, "[threefingers] " fmt "\n", ##__VA_ARGS__); \
        }                                                          \
    } while (0)

/* --------------------------------------------------------------------------
 * Per-Device Zero-Allocation Gesture State Machine
 * -------------------------------------------------------------------------- */

typedef enum {
    GESTURE_IDLE      = 0,
    GESTURE_GATHERING = 1,
    GESTURE_ARMED_3   = 2,
    GESTURE_RELEASING = 3,
    GESTURE_CANCELLED = 4,
} GestureState;

typedef struct {
    bool     active;
    bool     seen_this_frame;
    bool     is_palm;
    int32_t  path_id;
    double   start_time;
    float    start_x;
    float    start_y;
    float    cur_x;
    float    cur_y;
    float    cur_vel_sq;
    float    max_disp_sq;
} TrackedTouch;

typedef struct {
    MTDeviceRef  device;
    TrackedTouch paths[MAX_TRACKED_PATHS];
    GestureState tap_state;
    uint32_t     session_gen;
    int          max_valid_seen;
    double       first_down_time;
    double       release_start_time;
    float        armed_cx;
    float        armed_cy;
    bool         click_ready;
} DeviceTracker;

static os_unfair_lock g_devices_lock = OS_UNFAIR_LOCK_INIT;
static DeviceTracker  g_devices[MAX_DEVICES];
static int            g_device_count = 0;

/* Lock-free bridge between 120Hz MT thread and CGEventTap on main thread */
static _Atomic uint32_t g_global_session_gen = 1;
static _Atomic uint32_t g_armed_click_gen    = 0; /* non-zero == 3-finger click armed for this session gen */
static _Atomic uint32_t g_consumed_click_gen = 0; /* session gen already consumed by physical click */
static _Atomic double   g_last_fire_time     = 0.0;

/* CoreGraphics / IOKit globals (main thread) */
static CGEventSourceRef      g_event_source      = NULL;
static CFMachPortRef         g_event_tap         = NULL;
static CFRunLoopSourceRef    g_event_tap_source  = NULL;
static bool                  g_middle_held       = false;
static bool                  g_running           = true;

static io_connect_t          g_power_root        = 0;
static IONotificationPortRef g_power_notify_port = NULL;
static io_object_t           g_power_notifier    = 0;

static IONotificationPortRef g_usb_notify_port   = NULL;
static io_iterator_t         g_matched_iter      = 0;
static io_iterator_t         g_terminated_iter   = 0;
static bool                  g_refresh_pending   = false;

/* --------------------------------------------------------------------------
 * Palm Rejection & Geometry Helpers
 * -------------------------------------------------------------------------- */

static inline bool is_typing_active(void) {
    if (!g_cfg.palm_rejection || g_cfg.typing_guard_sec <= 0.0) {
        return false;
    }
    CFTimeInterval since_key = CGEventSourceSecondsSinceLastEventType(
        kCGEventSourceStateCombinedSessionState, kCGEventKeyDown);
    return since_key < g_cfg.typing_guard_sec;
}

static inline bool is_contact_palm_hard(const MTTouch *t) {
    if (!g_cfg.palm_rejection) {
        return false;
    }
    if (t->majorAxis > g_cfg.palm_major_axis_mm ||
        t->minorAxis > g_cfg.palm_minor_axis_mm ||
        t->zTotal > g_cfg.palm_z_total) {
        return true;
    }
    if (t->majorAxis > 0.0f && t->minorAxis > 0.0f &&
        (t->majorAxis * t->minorAxis) > g_cfg.palm_area_mm2) {
        return true;
    }
    return false;
}

static inline bool is_contact_palm_edge(const MTTouch *t) {
    if (!g_cfg.palm_rejection) {
        return false;
    }
    float x = t->normalizedVector.position.x;
    float y = t->normalizedVector.position.y;

    /* Outer side/bottom edge resting palm or thumb base */
    if (x < 0.055f || x > 0.945f || y < 0.045f) {
        if (t->majorAxis > 14.0f || t->minorAxis > 11.0f || t->zTotal > 1.6f) {
            return true;
        }
    }
    /* Bottom corners (classic MacBook palm-rest zone) */
    if ((x < 0.14f || x > 0.86f) && y < 0.14f) {
        if (t->majorAxis > 16.0f || t->zTotal > 2.0f) {
            return true;
        }
    }
    return false;
}

static inline bool is_cluster_valid(const TrackedTouch *a,
                                    const TrackedTouch *b,
                                    const TrackedTouch *c) {
    if (!g_cfg.palm_rejection) {
        return true;
    }
    float max_sq = g_cfg.max_cluster_dist * g_cfg.max_cluster_dist;

    float dx1 = a->cur_x - b->cur_x, dy1 = a->cur_y - b->cur_y;
    float dx2 = b->cur_x - c->cur_x, dy2 = b->cur_y - c->cur_y;
    float dx3 = a->cur_x - c->cur_x, dy3 = a->cur_y - c->cur_y;

    if ((dx1 * dx1 + dy1 * dy1) > max_sq ||
        (dx2 * dx2 + dy2 * dy2) > max_sq ||
        (dx3 * dx3 + dy3 * dy3) > max_sq) {
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Synthetic Middle Click (for 3-finger tap)
 * -------------------------------------------------------------------------- */

static void post_synthetic_middle_click_on_main(void) {
    if (!g_event_source) {
        return;
    }

    CGEventRef probe = CGEventCreate(NULL);
    CGPoint loc = probe ? CGEventGetLocation(probe) : CGPointZero;
    if (probe) {
        CFRelease(probe);
    }

    CGEventFlags mods = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState);

    CGEventRef down = CGEventCreateMouseEvent(
        g_event_source, kCGEventOtherMouseDown, loc, kCGMouseButtonCenter);
    CGEventRef up = CGEventCreateMouseEvent(
        g_event_source, kCGEventOtherMouseUp, loc, kCGMouseButtonCenter);

    if (!down || !up) {
        if (down) CFRelease(down);
        if (up) CFRelease(up);
        return;
    }

    CGEventSetIntegerValueField(down, kCGMouseEventButtonNumber, kCGMouseButtonCenter);
    CGEventSetIntegerValueField(down, kCGMouseEventClickState, 1);
    CGEventSetFlags(down, mods);

    CGEventSetIntegerValueField(up, kCGMouseEventButtonNumber, kCGMouseButtonCenter);
    CGEventSetIntegerValueField(up, kCGMouseEventClickState, 1);
    CGEventSetFlags(up, mods);

    CGEventPost(kCGHIDEventTap, down);
    CFRelease(down);

    /* Non-blocking 6ms release for reliable handling in Electron/browsers/games */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, CLICK_UP_DELAY_NS),
                   dispatch_get_main_queue(), ^{
        CGEventPost(kCGHIDEventTap, up);
        CFRelease(up);
    });

    LOG_V("TAP -> middle click at (%.0f, %.0f)", loc.x, loc.y);
}

static void trigger_tap_middle_click(double now) {
    double last = atomic_load_explicit(&g_last_fire_time, memory_order_relaxed);
    if ((now - last) < g_cfg.cooldown_sec) {
        LOG_V("tap suppressed (cooldown)");
        return;
    }
    if (is_typing_active()) {
        LOG_V("tap suppressed (typing guard)");
        return;
    }
    atomic_store_explicit(&g_last_fire_time, now, memory_order_relaxed);
    dispatch_async(dispatch_get_main_queue(), ^{
        post_synthetic_middle_click_on_main();
    });
}

/* --------------------------------------------------------------------------
 * Recompute Global Click-Armed Atomic State Across All Trackpads
 * -------------------------------------------------------------------------- */

static void update_global_click_armed_locked(void) {
    uint32_t armed_gen = 0;
    for (int i = 0; i < g_device_count; i++) {
        if (g_devices[i].click_ready) {
            armed_gen = g_devices[i].session_gen;
            break;
        }
    }
    atomic_store_explicit(&g_armed_click_gen, armed_gen, memory_order_release);
}

/* --------------------------------------------------------------------------
 * 120Hz Hardware Multitouch Frame Callback (Zero Heap Allocations)
 * -------------------------------------------------------------------------- */

static TrackedTouch *find_or_alloc_path(DeviceTracker *dev, int32_t path_id) {
    TrackedTouch *free_slot = NULL;
    for (int i = 0; i < MAX_TRACKED_PATHS; i++) {
        if (dev->paths[i].active) {
            if (dev->paths[i].path_id == path_id) {
                return &dev->paths[i];
            }
        } else if (!free_slot) {
            free_slot = &dev->paths[i];
        }
    }
    if (free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->active  = true;
        free_slot->path_id = path_id;
    }
    return free_slot;
}

static int mt_contact_callback(MTDeviceRef device,
                               MTTouch *touches,
                               int nTouches,
                               double timestamp,
                               int frame) {
    (void)timestamp;
    (void)frame;

    double now = now_monotonic_sec();

    os_unfair_lock_lock(&g_devices_lock);

    DeviceTracker *dev = NULL;
    for (int i = 0; i < g_device_count; i++) {
        if (g_devices[i].device == device) {
            dev = &g_devices[i];
            break;
        }
    }
    if (!dev) {
        os_unfair_lock_unlock(&g_devices_lock);
        return 0;
    }

    /* 1. Mark all currently tracked paths as unseen for this frame */
    for (int i = 0; i < MAX_TRACKED_PATHS; i++) {
        dev->paths[i].seen_this_frame = false;
    }

    /* 2. Ingest all touches in this frame */
    for (int i = 0; i < nTouches; i++) {
        const MTTouch *t = &touches[i];
        bool is_touching = (t->state == MTTouchStateMakeTouch ||
                            t->state == MTTouchStateTouching);
        if (!is_touching) {
            continue;
        }

        TrackedTouch *slot = find_or_alloc_path(dev, t->pathIndex);
        if (!slot) {
            continue;
        }

        float x  = t->normalizedVector.position.x;
        float y  = t->normalizedVector.position.y;
        float vx = t->normalizedVector.velocity.x;
        float vy = t->normalizedVector.velocity.y;
        float v2 = vx * vx + vy * vy;

        if (slot->start_time == 0.0) {
            /* New contact landing on glass */
            slot->start_time  = now;
            slot->start_x     = x;
            slot->start_y     = y;
            slot->cur_x       = x;
            slot->cur_y       = y;
            slot->cur_vel_sq  = v2;
            slot->max_disp_sq = 0.0f;
            slot->is_palm     = is_contact_palm_hard(t) || is_contact_palm_edge(t);
            if (slot->is_palm) {
                LOG_V("palm rejected on land: id=%d pos=(%.2f,%.2f) axis=(%.1f,%.1f) z=%.2f",
                      t->pathIndex, x, y, t->majorAxis, t->minorAxis, t->zTotal);
            }
        } else {
            /* Existing contact update */
            slot->cur_x      = x;
            slot->cur_y      = y;
            slot->cur_vel_sq = v2;
            float dx = x - slot->start_x;
            float dy = y - slot->start_y;
            float d2 = dx * dx + dy * dy;
            if (d2 > slot->max_disp_sq) {
                slot->max_disp_sq = d2;
            }
            /* Sticky palm promotion if contact expands into a palm */
            if (!slot->is_palm && is_contact_palm_hard(t)) {
                slot->is_palm = true;
                LOG_V("palm promoted mid-touch: id=%d axis=(%.1f,%.1f) z=%.2f",
                      t->pathIndex, t->majorAxis, t->minorAxis, t->zTotal);
            }
        }
        slot->seen_this_frame = true;
    }

    /* 3. Retire lifted contacts & collect valid non-palm contacts */
    const TrackedTouch *valid[MAX_TRACKED_PATHS];
    int valid_count = 0;

    for (int i = 0; i < MAX_TRACKED_PATHS; i++) {
        if (!dev->paths[i].active) {
            continue;
        }
        if (!dev->paths[i].seen_this_frame) {
            dev->paths[i].active = false;
            continue;
        }
        if (!dev->paths[i].is_palm) {
            valid[valid_count++] = &dev->paths[i];
        }
    }

    /* 4. Manage touch session lifecycle */
    if (valid_count == 0) {
        /* All valid fingers are off the trackpad */
        bool fire_tap = false;

        if (g_cfg.enable_tap &&
            (dev->tap_state == GESTURE_ARMED_3 || dev->tap_state == GESTURE_RELEASING)) {
            uint32_t consumed = atomic_load_explicit(&g_consumed_click_gen, memory_order_acquire);
            double total_dur = now - dev->first_down_time;
            double rel_dur   = (dev->tap_state == GESTURE_RELEASING)
                                   ? (now - dev->release_start_time)
                                   : 0.0;

            if (consumed != dev->session_gen &&
                total_dur >= g_cfg.min_tap_duration_sec &&
                total_dur <= g_cfg.max_tap_duration_sec &&
                rel_dur <= g_cfg.max_release_spread_tap) {
                fire_tap = true;
            } else {
                LOG_V("tap rejected on lift: dur=%.3fs rel=%.3fs consumed=%d",
                      total_dur, rel_dur, consumed == dev->session_gen);
            }
        }

        dev->tap_state          = GESTURE_IDLE;
        dev->max_valid_seen     = 0;
        dev->first_down_time    = 0.0;
        dev->release_start_time = 0.0;
        dev->click_ready        = false;
        update_global_click_armed_locked();

        os_unfair_lock_unlock(&g_devices_lock);

        if (fire_tap) {
            trigger_tap_middle_click(now);
        }
        return 0;
    }

    /* New touch session starting from idle */
    if (dev->tap_state == GESTURE_IDLE) {
        dev->session_gen = atomic_fetch_add_explicit(&g_global_session_gen, 1, memory_order_relaxed) + 1;
        dev->tap_state       = GESTURE_GATHERING;
        dev->max_valid_seen  = valid_count;
        dev->first_down_time = now;
    } else if (valid_count > dev->max_valid_seen) {
        dev->max_valid_seen = valid_count;
    }

    /* Check if physical click already consumed this touch session */
    uint32_t consumed = atomic_load_explicit(&g_consumed_click_gen, memory_order_acquire);
    if (consumed == dev->session_gen && dev->tap_state != GESTURE_CANCELLED) {
        dev->tap_state = GESTURE_CANCELLED;
    }

    /* Never allow 4+ finger gestures to trigger 3-finger tap or click */
    if (valid_count > TARGET_FINGERS || dev->max_valid_seen > TARGET_FINGERS) {
        if (dev->tap_state != GESTURE_CANCELLED) {
            LOG_V("cancelled: >3 fingers (%d)", valid_count);
        }
        dev->tap_state   = GESTURE_CANCELLED;
        dev->click_ready = false;
        update_global_click_armed_locked();
        os_unfair_lock_unlock(&g_devices_lock);
        return 0;
    }

    /* 5. Evaluate 3-finger physical click readiness (independent of tap hold duration!) */
    bool click_ready_now = false;
    if (g_cfg.enable_click && valid_count == TARGET_FINGERS) {
        double t_min = valid[0]->start_time, t_max = valid[0]->start_time;
        bool stationary = (valid[0]->cur_vel_sq < 0.25f);
        for (int i = 1; i < TARGET_FINGERS; i++) {
            if (valid[i]->start_time < t_min) t_min = valid[i]->start_time;
            if (valid[i]->start_time > t_max) t_max = valid[i]->start_time;
            if (valid[i]->cur_vel_sq >= 0.25f) stationary = false;
        }
        double spread = t_max - t_min;
        if (stationary &&
            spread <= g_cfg.max_landing_spread_click &&
            is_cluster_valid(valid[0], valid[1], valid[2])) {
            click_ready_now = true;
        }
    }
    dev->click_ready = click_ready_now;
    update_global_click_armed_locked();

    /* 6. Advance 3-finger tap state machine (once per frame) */
    if (g_cfg.enable_tap && dev->tap_state != GESTURE_CANCELLED) {
        float max_disp_sq = g_cfg.max_tap_disp * g_cfg.max_tap_disp;

        /* Any single finger moving beyond tap threshold cancels tap (swipe/drag guard) */
        for (int i = 0; i < valid_count; i++) {
            if (valid[i]->max_disp_sq > max_disp_sq) {
                LOG_V("tap cancelled: finger moved (d=%.3f)", sqrtf(valid[i]->max_disp_sq));
                dev->tap_state = GESTURE_CANCELLED;
                break;
            }
        }

        if (dev->tap_state != GESTURE_CANCELLED &&
            (now - dev->first_down_time) > g_cfg.max_tap_duration_sec) {
            LOG_V("tap cancelled: held > %.2fs", g_cfg.max_tap_duration_sec);
            dev->tap_state = GESTURE_CANCELLED;
        }

        switch (dev->tap_state) {
        case GESTURE_GATHERING:
            if (valid_count == TARGET_FINGERS) {
                double t_min = valid[0]->start_time, t_max = valid[0]->start_time;
                for (int i = 1; i < TARGET_FINGERS; i++) {
                    if (valid[i]->start_time < t_min) t_min = valid[i]->start_time;
                    if (valid[i]->start_time > t_max) t_max = valid[i]->start_time;
                }
                double spread = t_max - t_min;
                if (spread > g_cfg.max_landing_spread_tap) {
                    LOG_V("tap cancelled: staggered landing %.3fs > %.3fs (resting finger)",
                          spread, g_cfg.max_landing_spread_tap);
                    dev->tap_state = GESTURE_CANCELLED;
                } else if (!is_cluster_valid(valid[0], valid[1], valid[2])) {
                    LOG_V("tap cancelled: cluster too wide (palm/thumb outlier)");
                    dev->tap_state = GESTURE_CANCELLED;
                } else {
                    dev->tap_state       = GESTURE_ARMED_3;
                    dev->first_down_time = t_min;
                    dev->armed_cx = (valid[0]->cur_x + valid[1]->cur_x + valid[2]->cur_x) / 3.0f;
                    dev->armed_cy = (valid[0]->cur_y + valid[1]->cur_y + valid[2]->cur_y) / 3.0f;
                    LOG_V("tap armed (spread=%.3fs)", spread);
                }
            }
            break;

        case GESTURE_ARMED_3:
            if (valid_count == TARGET_FINGERS) {
                float cx = (valid[0]->cur_x + valid[1]->cur_x + valid[2]->cur_x) / 3.0f;
                float cy = (valid[0]->cur_y + valid[1]->cur_y + valid[2]->cur_y) / 3.0f;
                float cdx = cx - dev->armed_cx;
                float cdy = cy - dev->armed_cy;
                if ((cdx * cdx + cdy * cdy) > (g_cfg.max_centroid_disp * g_cfg.max_centroid_disp)) {
                    LOG_V("tap cancelled: centroid drifted (swipe)");
                    dev->tap_state = GESTURE_CANCELLED;
                }
            } else if (valid_count < TARGET_FINGERS) {
                dev->tap_state          = GESTURE_RELEASING;
                dev->release_start_time = now;
            }
            break;

        case GESTURE_RELEASING:
            if (valid_count >= TARGET_FINGERS) {
                LOG_V("tap cancelled: finger re-landed during release");
                dev->tap_state = GESTURE_CANCELLED;
            } else if ((now - dev->release_start_time) > g_cfg.max_release_spread_tap) {
                LOG_V("tap cancelled: release too slow");
                dev->tap_state = GESTURE_CANCELLED;
            }
            break;

        case GESTURE_IDLE:
        case GESTURE_CANCELLED:
            break;
        }
    }

    os_unfair_lock_unlock(&g_devices_lock);
    return 0;
}

/* --------------------------------------------------------------------------
 * CGEventTap for 3-Finger Physical Click & Middle-Click-Drag Conversion
 * -------------------------------------------------------------------------- */

static CGEventRef mouse_event_tap_callback(CGEventTapProxy proxy,
                                           CGEventType type,
                                           CGEventRef event,
                                           void *refcon) {
    (void)proxy;
    (void)refcon;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (g_event_tap) {
            CGEventTapEnable(g_event_tap, true);
            LOG_V("event tap re-enabled after timeout");
        }
        return event;
    }

    if (type == kCGEventLeftMouseDown) {
        uint32_t armed_gen = atomic_load_explicit(&g_armed_click_gen, memory_order_acquire);
        if (armed_gen != 0) {
            double now = now_monotonic_sec();
            atomic_store_explicit(&g_consumed_click_gen, armed_gen, memory_order_release);
            atomic_store_explicit(&g_last_fire_time, now, memory_order_relaxed);
            g_middle_held = true;

            CGEventSetType(event, kCGEventOtherMouseDown);
            CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, kCGMouseButtonCenter);
            LOG_V("CLICK -> middle mouse down");
        }
        return event;
    }

    if (type == kCGEventLeftMouseDragged && g_middle_held) {
        CGEventSetType(event, kCGEventOtherMouseDragged);
        CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, kCGMouseButtonCenter);
        return event;
    }

    if (type == kCGEventLeftMouseUp && g_middle_held) {
        g_middle_held = false;
        CGEventSetType(event, kCGEventOtherMouseUp);
        CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, kCGMouseButtonCenter);
        LOG_V("CLICK -> middle mouse up");
        return event;
    }

    return event;
}

static bool setup_click_event_tap(void) {
    if (!g_cfg.enable_click) {
        return true;
    }

    CGEventMask mask = CGEventMaskBit(kCGEventLeftMouseDown) |
                       CGEventMaskBit(kCGEventLeftMouseUp) |
                       CGEventMaskBit(kCGEventLeftMouseDragged);

    g_event_tap = CGEventTapCreate(kCGSessionEventTap,
                                   kCGHeadInsertEventTap,
                                   kCGEventTapOptionDefault,
                                   mask,
                                   mouse_event_tap_callback,
                                   NULL);
    if (!g_event_tap) {
        fprintf(stderr, "Error: failed to create CGEventTap (check Accessibility permissions)\n");
        return false;
    }

    g_event_tap_source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, g_event_tap, 0);
    if (!g_event_tap_source) {
        CFRelease(g_event_tap);
        g_event_tap = NULL;
        return false;
    }

    CFRunLoopAddSource(CFRunLoopGetMain(), g_event_tap_source, kCFRunLoopCommonModes);
    CGEventTapEnable(g_event_tap, true);
    return true;
}

static void teardown_click_event_tap(void) {
    if (g_event_tap) {
        CGEventTapEnable(g_event_tap, false);
    }
    if (g_event_tap_source) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), g_event_tap_source, kCFRunLoopCommonModes);
        CFRelease(g_event_tap_source);
        g_event_tap_source = NULL;
    }
    if (g_event_tap) {
        CFMachPortInvalidate(g_event_tap);
        CFRelease(g_event_tap);
        g_event_tap = NULL;
    }
}

/* --------------------------------------------------------------------------
 * Multitouch Device Lifecycle (Load, Start, Stop, Refresh)
 * -------------------------------------------------------------------------- */

static bool load_multitouch_framework(void) {
    const char *path = "/System/Library/PrivateFrameworks/MultitouchSupport.framework/MultitouchSupport";
    g_mt.handle = dlopen(path, RTLD_LAZY);
    if (!g_mt.handle) {
        fprintf(stderr, "Error: failed to load MultitouchSupport.framework: %s\n", dlerror());
        return false;
    }

    g_mt.createList         = (MTDeviceCreateListFn)dlsym(g_mt.handle, "MTDeviceCreateList");
    g_mt.registerCallback   = (MTRegisterContactFrameCallbackFn)dlsym(g_mt.handle, "MTRegisterContactFrameCallback");
    g_mt.unregisterCallback = (MTUnregisterContactFrameCallbackFn)dlsym(g_mt.handle, "MTUnregisterContactFrameCallback");
    g_mt.start              = (MTDeviceStartFn)dlsym(g_mt.handle, "MTDeviceStart");
    g_mt.stop               = (MTDeviceStopFn)dlsym(g_mt.handle, "MTDeviceStop");
    g_mt.release            = (MTDeviceReleaseFn)dlsym(g_mt.handle, "MTDeviceRelease");

    if (!g_mt.createList || !g_mt.registerCallback || !g_mt.start || !g_mt.stop) {
        fprintf(stderr, "Error: missing required MultitouchSupport symbols\n");
        return false;
    }
    return true;
}

static void stop_multitouch_devices(void) {
    MTDeviceRef to_stop[MAX_DEVICES];
    int count = 0;

    os_unfair_lock_lock(&g_devices_lock);
    count = g_device_count;
    for (int i = 0; i < count; i++) {
        to_stop[i] = g_devices[i].device;
    }
    g_device_count = 0;
    memset(g_devices, 0, sizeof(g_devices));
    atomic_store_explicit(&g_armed_click_gen, 0, memory_order_release);
    os_unfair_lock_unlock(&g_devices_lock);

    for (int i = 0; i < count; i++) {
        if (g_mt.unregisterCallback) {
            g_mt.unregisterCallback(to_stop[i], mt_contact_callback);
        }
        g_mt.stop(to_stop[i]);
        if (g_mt.release) {
            g_mt.release(to_stop[i]);
        }
    }
}

static int start_multitouch_devices(void) {
    stop_multitouch_devices();

    CFArrayRef list = g_mt.createList();
    if (!list) {
        LOG_V("no multitouch devices found");
        return 0;
    }

    CFIndex total = CFArrayGetCount(list);
    MTDeviceRef started_devs[MAX_DEVICES];
    int started = 0;

    os_unfair_lock_lock(&g_devices_lock);
    for (CFIndex i = 0; i < total && started < MAX_DEVICES; i++) {
        MTDeviceRef dev = (MTDeviceRef)CFArrayGetValueAtIndex(list, i);
        if (!dev) continue;
        CFRetain(dev);
        memset(&g_devices[started], 0, sizeof(DeviceTracker));
        g_devices[started].device = dev;
        started_devs[started] = dev;
        started++;
    }
    g_device_count = started;
    os_unfair_lock_unlock(&g_devices_lock);

    CFRelease(list);

    for (int i = 0; i < started; i++) {
        g_mt.registerCallback(started_devs[i], mt_contact_callback);
        g_mt.start(started_devs[i], 0);
    }

    LOG_V("attached to %d multitouch device(s)", started);
    return started;
}

static void schedule_device_refresh(int delay_ms) {
    if (g_refresh_pending || !g_running) {
        return;
    }
    g_refresh_pending = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ms * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        g_refresh_pending = false;
        if (!g_running) return;
        start_multitouch_devices();
        if (g_event_tap) {
            CGEventTapEnable(g_event_tap, true);
        }
    });
}

/* --------------------------------------------------------------------------
 * Sleep / Wake & External Trackpad Hot-Plug Recovery (IOKit)
 * -------------------------------------------------------------------------- */

static void power_callback(void *refcon, io_service_t service,
                           uint32_t messageType, void *messageArgument) {
    (void)refcon;
    (void)service;

    switch (messageType) {
    case kIOMessageCanSystemSleep:
        IOAllowPowerChange(g_power_root, (long)messageArgument);
        break;
    case kIOMessageSystemWillSleep:
        LOG_V("system sleeping -> pausing multitouch");
        stop_multitouch_devices();
        g_middle_held = false;
        IOAllowPowerChange(g_power_root, (long)messageArgument);
        break;
    case kIOMessageSystemHasPoweredOn:
        LOG_V("system woke -> re-attaching multitouch");
        schedule_device_refresh(600);
        break;
    default:
        break;
    }
}

static void mt_device_hotplug_callback(void *refcon, io_iterator_t iterator) {
    (void)refcon;
    bool changed = false;
    io_service_t service;
    while ((service = IOIteratorNext(iterator)) != 0) {
        IOObjectRelease(service);
        changed = true;
    }
    if (changed) {
        LOG_V("multitouch device topology changed -> refreshing");
        schedule_device_refresh(400);
    }
}

static void setup_system_observers(void) {
    /* Power sleep/wake notifications */
    g_power_root = IORegisterForSystemPower(NULL, &g_power_notify_port,
                                            power_callback, &g_power_notifier);
    if (g_power_root && g_power_notify_port) {
        CFRunLoopAddSource(CFRunLoopGetMain(),
                           IONotificationPortGetRunLoopSource(g_power_notify_port),
                           kCFRunLoopCommonModes);
    }

    /* External trackpad hot-plug notifications */
    g_usb_notify_port = IONotificationPortCreate(kIOMainPortDefault);
    if (g_usb_notify_port) {
        CFRunLoopAddSource(CFRunLoopGetMain(),
                           IONotificationPortGetRunLoopSource(g_usb_notify_port),
                           kCFRunLoopCommonModes);

        CFMutableDictionaryRef match1 = IOServiceMatching("AppleMultitouchDevice");
        if (match1 && IOServiceAddMatchingNotification(
                g_usb_notify_port, kIOMatchedNotification, match1,
                mt_device_hotplug_callback, NULL, &g_matched_iter) == KERN_SUCCESS) {
            io_service_t s;
            while ((s = IOIteratorNext(g_matched_iter)) != 0) IOObjectRelease(s);
        }

        CFMutableDictionaryRef match2 = IOServiceMatching("AppleMultitouchDevice");
        if (match2 && IOServiceAddMatchingNotification(
                g_usb_notify_port, kIOTerminatedNotification, match2,
                mt_device_hotplug_callback, NULL, &g_terminated_iter) == KERN_SUCCESS) {
            io_service_t s;
            while ((s = IOIteratorNext(g_terminated_iter)) != 0) IOObjectRelease(s);
        }
    }
}

static void teardown_system_observers(void) {
    if (g_matched_iter) {
        IOObjectRelease(g_matched_iter);
        g_matched_iter = 0;
    }
    if (g_terminated_iter) {
        IOObjectRelease(g_terminated_iter);
        g_terminated_iter = 0;
    }
    if (g_usb_notify_port) {
        IONotificationPortDestroy(g_usb_notify_port);
        g_usb_notify_port = NULL;
    }
    if (g_power_root) {
        IODeregisterForSystemPower(&g_power_notifier);
        if (g_power_notify_port) {
            IONotificationPortDestroy(g_power_notify_port);
            g_power_notify_port = NULL;
        }
        IOServiceClose(g_power_root);
        g_power_root = 0;
    }
}

/* --------------------------------------------------------------------------
 * Accessibility Permissions & CLI Commands
 * -------------------------------------------------------------------------- */

static bool check_accessibility(bool prompt) {
    const void *keys[]   = { kAXTrustedCheckOptionPrompt };
    const void *values[] = { prompt ? kCFBooleanTrue : kCFBooleanFalse };
    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    bool trusted = AXIsProcessTrustedWithOptions(opts);
    if (opts) CFRelease(opts);
    return trusted;
}

static void print_help(void) {
    printf("ThreeFingers v%s\n", APP_VERSION);
    printf("Ultra-lightweight 3-finger tap & click to middle click for macOS trackpads\n\n");
    printf("Usage:\n");
    printf("  threefingers [command] [options]\n\n");
    printf("Commands:\n");
    printf("  (default), daemon, run   Run the background service\n");
    printf("  setup                    Show service instructions and check foreground access\n");
    printf("  --help, -h               Show this help\n");
    printf("  --version, -v            Show version\n\n");
    printf("Options:\n");
    printf("  --tap-only               Only trigger on 3-finger tap\n");
    printf("  --click-only             Only trigger on 3-finger physical click\n");
    printf("  --no-palm-reject         Disable palm rejection filters\n");
    printf("  --max-tap-ms <ms>        Max 3-finger tap duration in ms (default: 300)\n");
    printf("  --typing-guard-ms <ms>   Suppress palm touches after typing in ms (default: 180, 0=off)\n");
    printf("  --verbose, -V            Print live touch & gesture diagnostics to stderr\n\n");
    printf("Homebrew service commands:\n");
    printf("  brew services start threefingers\n");
    printf("  brew services stop threefingers\n");
    printf("  brew services restart threefingers\n");
}

static void print_service_permissions(FILE *out) {
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    char *resolved = _NSGetExecutablePath(path, &size) == 0 ? realpath(path, NULL) : NULL;
    fprintf(out,
            "For Homebrew, enable threefingers in System Settings > Privacy & Security > Accessibility.\n"
            "If the entry is stale, remove it with -, then use + and Cmd+Shift+G to add and enable:\n"
            "  %s\n"
            "Then run: brew services restart threefingers\n",
            resolved ? resolved : "the installed threefingers executable");
    free(resolved);
}

static int run_setup(void) {
    printf("ThreeFingers v%s Setup\n", APP_VERSION);
    printf("======================\n\n");

    print_service_permissions(stdout);
    if (check_accessibility(false)) {
        printf("\nAccessibility is granted for this terminal session.\n");
        return 0;
    }

    printf("Accessibility permissions are required for ThreeFingers to work.\n");
    printf("Opening permission prompt...\n\n");

    if (check_accessibility(true)) {
        printf("Accessibility is granted for this terminal session.\n");
        return 0;
    }

    printf("Waiting up to 60s for terminal permission (Ctrl+C to cancel)...\n");
    fflush(stdout);

    for (int i = 1; i <= 60; i++) {
        sleep(1);
        if (check_accessibility(false)) {
            printf("\nAccessibility is granted for this terminal session.\n");
            return 0;
        }
        if (i % 10 == 0) {
            printf("  Still waiting... (%ds remaining)\n", 60 - i);
            fflush(stdout);
        }
    }

    fprintf(stderr, "\nTimed out waiting for terminal permission.\n");
    return 1;
}

static volatile sig_atomic_t g_wait_interrupted = 0;

static void wait_signal_handler(int sig) {
    (void)sig;
    g_wait_interrupted = 1;
}

static bool wait_for_accessibility(bool is_daemon) {
    if (check_accessibility(false)) {
        return true;
    }

    /* Prompt once so macOS auto-registers THIS exact binary (especially under launchd/brew services) */
    if (check_accessibility(true)) {
        return true;
    }

    if (!is_daemon) {
        fprintf(stderr, "Error: Accessibility permissions required. Run 'threefingers setup'.\n");
        return false;
    }

    fprintf(stderr, "Waiting for Accessibility permission.\n");
    print_service_permissions(stderr);
    fflush(stderr);

    g_wait_interrupted = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = wait_signal_handler;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    while (!g_wait_interrupted) {
        sleep(2);
        if (g_wait_interrupted) {
            return false;
        }
        if (check_accessibility(false)) {
            fprintf(stderr, "Accessibility permission granted; starting ThreeFingers.\n");
            fflush(stderr);
            return true;
        }
    }
    return false;
}

static int run_service(bool is_daemon) {
    if (!wait_for_accessibility(is_daemon)) {
        return g_wait_interrupted ? 0 : 1;
    }

    if (!load_multitouch_framework()) {
        return 1;
    }

    g_event_source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!g_event_source) {
        fprintf(stderr, "Error: failed to create CGEventSource\n");
        return 1;
    }

    if (!setup_click_event_tap()) {
        CFRelease(g_event_source);
        return 1;
    }

    int count = start_multitouch_devices();
    setup_system_observers();
    if (is_daemon) {
        fprintf(stderr, "ThreeFingers v%s: Accessibility granted, %d multitouch device(s) attached.\n",
                APP_VERSION, count);
    }

    /* Async-signal-safe shutdown via GCD signal sources */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);

    dispatch_source_t sigint_src = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_t sigterm_src = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());

    dispatch_block_t shutdown_handler = ^{
        LOG_V("shutting down cleanly");
        g_running = false;
        CFRunLoopStop(CFRunLoopGetMain());
    };
    dispatch_source_set_event_handler(sigint_src, shutdown_handler);
    dispatch_source_set_event_handler(sigterm_src, shutdown_handler);
    dispatch_resume(sigint_src);
    dispatch_resume(sigterm_src);

    LOG_V("running (v%s, devices=%d, tap=%s, click=%s, palm_reject=%s)",
          APP_VERSION, count,
          g_cfg.enable_tap ? "on" : "off",
          g_cfg.enable_click ? "on" : "off",
          g_cfg.palm_rejection ? "on" : "off");

    CFRunLoopRun();

    /* Clean teardown */
    dispatch_source_cancel(sigint_src);
    dispatch_source_cancel(sigterm_src);
    teardown_system_observers();
    stop_multitouch_devices();
    teardown_click_event_tap();
    if (g_event_source) {
        CFRelease(g_event_source);
        g_event_source = NULL;
    }
    return 0;
}

int main(int argc, char **argv) {
    bool do_setup  = false;
    bool is_daemon = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0 || strcmp(arg, "help") == 0) {
            print_help();
            return 0;
        } else if (strcmp(arg, "--version") == 0 || strcmp(arg, "-v") == 0 || strcmp(arg, "version") == 0) {
            printf("ThreeFingers v%s\n", APP_VERSION);
            return 0;
        } else if (strcmp(arg, "setup") == 0) {
            do_setup = true;
        } else if (strcmp(arg, "daemon") == 0 || strcmp(arg, "service") == 0) {
            is_daemon = true;
        } else if (strcmp(arg, "run") == 0) {
            /* Interactive foreground mode */
        } else if (strcmp(arg, "--verbose") == 0 || strcmp(arg, "-V") == 0) {
            g_cfg.verbose = true;
        } else if (strcmp(arg, "--tap-only") == 0) {
            g_cfg.enable_tap   = true;
            g_cfg.enable_click = false;
        } else if (strcmp(arg, "--click-only") == 0) {
            g_cfg.enable_tap   = false;
            g_cfg.enable_click = true;
        } else if (strcmp(arg, "--no-palm-reject") == 0) {
            g_cfg.palm_rejection = false;
        } else if (strcmp(arg, "--max-tap-ms") == 0 && (i + 1) < argc) {
            int ms = atoi(argv[++i]);
            if (ms >= 50 && ms <= 1000) {
                g_cfg.max_tap_duration_sec = ms / 1000.0;
            }
        } else if (strcmp(arg, "--typing-guard-ms") == 0 && (i + 1) < argc) {
            int ms = atoi(argv[++i]);
            if (ms >= 0 && ms <= 2000) {
                g_cfg.typing_guard_sec = ms / 1000.0;
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg);
            print_help();
            return 1;
        }
    }

    if (do_setup) {
        return run_setup();
    }
    return run_service(is_daemon);
}
