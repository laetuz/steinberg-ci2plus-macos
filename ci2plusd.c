#include "ci2plus_shm.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOMessage.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define VID_YAMAHA      0x0499
#define PID_CI2PLUS     0x1502

#define FRAMES_PER_MS   (CI2_SAMPLE_RATE / 1000)                  /* 48 */
#define BYTES_PER_FRAME (CI2_CHANNELS * 3)                        /* 6 (24-bit stereo) */
#define BYTES_PER_MS    (FRAMES_PER_MS * BYTES_PER_FRAME)         /* 288 */
#define IN_MAX_PKT      294
#define MS_PER_URB      8
#define NUM_URBS        8
#define TARGET_FILL     960.0                                     /* 20 ms target buffer */
#define MAX_CONSEC_ERR  5

typedef struct {
    IOUSBInterfaceInterface300 **intf;
    UInt8 pipeRef;
    UInt8 *buf;
    IOUSBIsocFrame frames[MS_PER_URB];
    int active;
} IsoUrb;

static volatile sig_atomic_t gQuit = 0;
static CI2Shm *gShm = NULL;
static mach_timebase_info_data_t gTimebase;

static IsoUrb gOutUrbs[NUM_URBS];
static IsoUrb gInUrbs[NUM_URBS];
static UInt64 gNextOutFrame = 0;
static UInt64 gNextInFrame = 0;
static int gConsecOutErr = 0;
static int gConsecInErr = 0;
static int gSessionStopping = 0;
static uint64_t gLastGoodTick = 0;
static CFRunLoopRef gStreamLoop = NULL;

/* Playback drift-tracking & de-click state */
static double gOutReadPos = 0.0;
static int gOutSynced = 0;
static uint32_t gLastOutSession = 0;
static double gOutErrLp = 0.0;
static float gOutFade = 0.0f;

static void handle_signal(int sig) {
    (void)sig;
    gQuit = 1;
    if (gStreamLoop) {
        CFRunLoopStop(gStreamLoop);
    }
}

static uint64_t host_ticks_to_ms(uint64_t ticks) {
    return (ticks * gTimebase.numer) / (gTimebase.denom * 1000000ULL);
}

static inline int32_t float_to_s24(float x) {
    if (x > 0.9999998f) x = 0.9999998f;
    else if (x < -1.0f) x = -1.0f;
    return (int32_t)lrintf(x * 8388607.0f);
}

static inline float s24_to_float(const uint8_t *p) {
    int32_t s = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
    if (s & 0x800000) s |= 0xFF000000;
    return (float)s * (1.0f / 8388608.0f);
}

static void fill_out_pcm(uint8_t *dst, int numFrames) {
    uint32_t ioRunning = atomic_load_explicit(&gShm->hal_io_running, memory_order_acquire);
    uint32_t sess = atomic_load_explicit(&gShm->out_session_id, memory_order_acquire);
    uint64_t wpos = atomic_load_explicit(&gShm->out_write_pos, memory_order_acquire);
    uint64_t lastWrite = atomic_load_explicit(&gShm->out_last_write_tick, memory_order_relaxed);
    uint64_t now = mach_absolute_time();

    int writeStale = (lastWrite == 0) || (now > lastWrite && host_ticks_to_ms(now - lastWrite) > 120);

    if (!ioRunning || writeStale) {
        gOutSynced = 0;
        gOutErrLp = 0.0;
        if (gOutFade <= 0.0001f) {
            memset(dst, 0, (size_t)numFrames * BYTES_PER_FRAME);
            return;
        }
    }

    if (sess != gLastOutSession) {
        gLastOutSession = sess;
        gOutSynced = 0;
        gOutErrLp = 0.0;
    }

    if (ioRunning && !writeStale && !gOutSynced) {
        if (wpos >= (uint64_t)TARGET_FILL) {
            gOutReadPos = (double)(wpos - (uint64_t)TARGET_FILL);
            gOutSynced = 1;
        } else if (wpos >= 512) {
            gOutReadPos = 0.0;
            gOutSynced = 1;
        } else {
            memset(dst, 0, (size_t)numFrames * BYTES_PER_FRAME);
            return;
        }
    }

    double avail = (double)wpos - gOutReadPos;
    if (ioRunning && !writeStale) {
        if (avail < (double)numFrames + 8.0 || avail > 4096.0) {
            if (wpos >= (uint64_t)TARGET_FILL) {
                gOutReadPos = (double)(wpos - (uint64_t)TARGET_FILL);
                avail = TARGET_FILL;
                gOutErrLp = 0.0;
                gOutFade = 0.0f;
            } else {
                memset(dst, 0, (size_t)numFrames * BYTES_PER_FRAME);
                return;
            }
        }
    }

    /* Gentle proportional drift tracking (max +/- 500 ppm, inaudible) */
    double err = avail - TARGET_FILL;
    gOutErrLp += 0.01 * (err - gOutErrLp);
    double adj = gOutErrLp * 1.5e-6;
    if (adj > 0.0005) adj = 0.0005;
    if (adj < -0.0005) adj = -0.0005;
    double step = 1.0 + adj;

    const float fadeStep = 1.0f / 64.0f;
    int playing = (ioRunning && !writeStale && gOutSynced);

    for (int i = 0; i < numFrames; i++) {
        if (playing) {
            if (gOutFade < 1.0f) {
                gOutFade += fadeStep;
                if (gOutFade > 1.0f) gOutFade = 1.0f;
            }
        } else {
            if (gOutFade > 0.0f) {
                gOutFade -= fadeStep;
                if (gOutFade < 0.0f) gOutFade = 0.0f;
            }
        }

        float fl = 0.0f, fr = 0.0f;
        if (gOutFade > 0.0f && gOutReadPos + 1.0 < (double)wpos) {
            uint64_t idx0 = (uint64_t)gOutReadPos;
            float frac = (float)(gOutReadPos - (double)idx0);
            uint32_t m0 = (uint32_t)(idx0 & CI2_RING_MASK) * CI2_CHANNELS;
            uint32_t m1 = (uint32_t)((idx0 + 1u) & CI2_RING_MASK) * CI2_CHANNELS;

            fl = gShm->out_buf[m0 + 0] + frac * (gShm->out_buf[m1 + 0] - gShm->out_buf[m0 + 0]);
            fr = gShm->out_buf[m0 + 1] + frac * (gShm->out_buf[m1 + 1] - gShm->out_buf[m0 + 1]);
            fl *= gOutFade;
            fr *= gOutFade;
            gOutReadPos += step;
        }

        int32_t sl = float_to_s24(fl);
        int32_t sr = float_to_s24(fr);
        int off = i * BYTES_PER_FRAME;
        dst[off + 0] = (uint8_t)(sl & 0xFF);
        dst[off + 1] = (uint8_t)((sl >> 8) & 0xFF);
        dst[off + 2] = (uint8_t)((sl >> 16) & 0xFF);
        dst[off + 3] = (uint8_t)(sr & 0xFF);
        dst[off + 4] = (uint8_t)((sr >> 8) & 0xFF);
        dst[off + 5] = (uint8_t)((sr >> 16) & 0xFF);
    }

    atomic_store_explicit(&gShm->out_read_pos, (uint64_t)gOutReadPos, memory_order_release);
}

static void submit_out_urb(IsoUrb *u);
static void submit_in_urb(IsoUrb *u);

static int count_active_out(void) {
    int n = 0;
    for (int i = 0; i < NUM_URBS; i++) {
        if (gOutUrbs[i].active) n++;
    }
    return n;
}

static void trigger_stop_session(const char *reason) {
    if (!gSessionStopping) {
        fprintf(stderr, "ci2plusd: stopping session (%s)\n", reason);
        gSessionStopping = 1;
    }
    if (gStreamLoop) {
        CFRunLoopStop(gStreamLoop);
    }
}

static void out_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsoUrb *u = (IsoUrb *)refcon;
    u->active = 0;

    if (result == kIOReturnSuccess) {
        gConsecOutErr = 0;
        gLastGoodTick = mach_absolute_time();
        atomic_fetch_add_explicit(&gShm->daemon_heartbeat, 1u, memory_order_relaxed);
    } else {
        gConsecOutErr++;
        fprintf(stderr, "ci2plusd: OUT callback error 0x%x (consec=%d)\n", result, gConsecOutErr);
        if (gConsecOutErr >= MAX_CONSEC_ERR ||
            result == kIOReturnNoDevice ||
            result == kIOReturnNotResponding ||
            result == kIOReturnAborted) {
            trigger_stop_session("OUT callback failure");
            return;
        }
    }

    if (!gSessionStopping && !gQuit) {
        submit_out_urb(u);
    } else if (count_active_out() == 0 && gStreamLoop) {
        CFRunLoopStop(gStreamLoop);
    }
}

static void submit_out_urb(IsoUrb *u) {
    fill_out_pcm(u->buf, FRAMES_PER_MS * MS_PER_URB);
    for (int i = 0; i < MS_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = BYTES_PER_MS;
        u->frames[i].frActCount = 0;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        UInt64 startFrame = gNextOutFrame;
        gNextOutFrame += MS_PER_URB;
        u->active = 1;
        IOReturn kr = (*u->intf)->WriteIsochPipeAsync(u->intf, u->pipeRef, u->buf,
                                                      startFrame, MS_PER_URB,
                                                      u->frames, out_callback, u);
        if (kr == kIOReturnSuccess) return;

        u->active = 0;
        if (attempt == 0 && (kr == kIOReturnIsoTooOld || kr == kIOReturnIsoTooNew)) {
            UInt64 busFrame = 0;
            AbsoluteTime atTime;
            if ((*u->intf)->GetBusFrameNumber(u->intf, &busFrame, &atTime) == kIOReturnSuccess) {
                fprintf(stderr, "ci2plusd: OUT frame slip (0x%x), resyncing to busFrame %llu\n", kr, busFrame);
                gNextOutFrame = busFrame + 24;
                continue;
            }
        }

        gConsecOutErr++;
        fprintf(stderr, "ci2plusd: WriteIsochPipeAsync failed 0x%x (consec=%d, active=%d)\n",
                kr, gConsecOutErr, count_active_out());
        if (gConsecOutErr >= MAX_CONSEC_ERR || count_active_out() == 0 ||
            kr == kIOReturnNoDevice || kr == kIOReturnNotResponding || kr == kIOReturnAborted) {
            trigger_stop_session("OUT submit failure");
        }
        return;
    }
}

static void in_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsoUrb *u = (IsoUrb *)refcon;
    u->active = 0;

    if (result == kIOReturnSuccess) {
        gConsecInErr = 0;
        gLastGoodTick = mach_absolute_time();
        uint64_t wpos = atomic_load_explicit(&gShm->in_write_pos, memory_order_relaxed);
        for (int f = 0; f < MS_PER_URB; f++) {
            int bytes = u->frames[f].frActCount;
            int frames = bytes / BYTES_PER_FRAME;
            const uint8_t *p = u->buf + f * IN_MAX_PKT;
            for (int i = 0; i < frames; i++) {
                uint32_t m = (uint32_t)(wpos & CI2_RING_MASK) * CI2_CHANNELS;
                gShm->in_buf[m + 0] = s24_to_float(p + i * 6 + 0);
                gShm->in_buf[m + 1] = s24_to_float(p + i * 6 + 3);
                wpos++;
            }
        }
        atomic_store_explicit(&gShm->in_write_pos, wpos, memory_order_release);
    } else {
        gConsecInErr++;
        if (gConsecInErr >= MAX_CONSEC_ERR ||
            result == kIOReturnNoDevice ||
            result == kIOReturnNotResponding ||
            result == kIOReturnAborted) {
            trigger_stop_session("IN callback failure");
            return;
        }
    }

    if (!gSessionStopping && !gQuit) {
        submit_in_urb(u);
    }
}

static void submit_in_urb(IsoUrb *u) {
    for (int i = 0; i < MS_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = IN_MAX_PKT;
        u->frames[i].frActCount = 0;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        UInt64 startFrame = gNextInFrame;
        gNextInFrame += MS_PER_URB;
        u->active = 1;
        IOReturn kr = (*u->intf)->ReadIsochPipeAsync(u->intf, u->pipeRef, u->buf,
                                                     startFrame, MS_PER_URB,
                                                     u->frames, in_callback, u);
        if (kr == kIOReturnSuccess) return;

        u->active = 0;
        if (attempt == 0 && (kr == kIOReturnIsoTooOld || kr == kIOReturnIsoTooNew)) {
            UInt64 busFrame = 0;
            AbsoluteTime atTime;
            if ((*u->intf)->GetBusFrameNumber(u->intf, &busFrame, &atTime) == kIOReturnSuccess) {
                gNextInFrame = busFrame + 24;
                continue;
            }
        }

        gConsecInErr++;
        if (gConsecInErr >= MAX_CONSEC_ERR ||
            kr == kIOReturnNoDevice || kr == kIOReturnNotResponding || kr == kIOReturnAborted) {
            trigger_stop_session("IN submit failure");
        }
        return;
    }
}

static void watchdog_timer_cb(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    uint64_t now = mach_absolute_time();
    uint64_t staleMs = (now > gLastGoodTick) ? host_ticks_to_ms(now - gLastGoodTick) : 0;
    if (gQuit || gSessionStopping || staleMs > 1000 || count_active_out() == 0) {
        trigger_stop_session("watchdog timeout / device stalled");
    }
}

static void device_interest_cb(void *refcon, io_service_t service, natural_t msgType, void *msgArg) {
    (void)refcon; (void)service; (void)msgArg;
    if (msgType == kIOMessageServiceIsTerminated) {
        trigger_stop_session("USB device unplugged/reset");
    }
}

static IOReturn set_sample_rate(IOUSBDeviceInterface320 **dev, UInt16 epAddr, uint32_t rate) {
    uint8_t data[3] = {
        (uint8_t)(rate & 0xFF),
        (uint8_t)((rate >> 8) & 0xFF),
        (uint8_t)((rate >> 16) & 0xFF)
    };
    IOUSBDevRequest req;
    memset(&req, 0, sizeof(req));
    req.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBClass, kUSBEndpoint);
    req.bRequest = 0x01;
    req.wValue = 0x0100;
    req.wIndex = epAddr;
    req.wLength = 3;
    req.pData = data;
    return (*dev)->DeviceRequest(dev, &req);
}

static IOUSBInterfaceInterface300 **open_audio_interface(IOUSBDeviceInterface320 **dev, UInt8 targetIntfNum, UInt8 *outPipeRef) {
    IOUSBFindInterfaceRequest req;
    req.bInterfaceClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceSubClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceProtocol = kIOUSBFindInterfaceDontCare;
    req.bAlternateSetting = kIOUSBFindInterfaceDontCare;

    io_iterator_t iter = 0;
    if ((*dev)->CreateInterfaceIterator(dev, &req, &iter) != KERN_SUCCESS) return NULL;

    IOUSBInterfaceInterface300 **result = NULL;
    io_service_t svc;
    while ((svc = IOIteratorNext(iter)) != 0) {
        IOCFPlugInInterface **plugIn = NULL;
        SInt32 score = 0;
        if (IOCreatePlugInInterfaceForService(svc, kIOUSBInterfaceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plugIn, &score) == KERN_SUCCESS && plugIn) {
            IOUSBInterfaceInterface300 **intf = NULL;
            if ((*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
                                          (LPVOID *)&intf) == S_OK && intf) {
                UInt8 intfNum = 0;
                (*intf)->GetInterfaceNumber(intf, &intfNum);
                if (intfNum == targetIntfNum) {
                    if ((*intf)->USBInterfaceOpen(intf) == KERN_SUCCESS) {
                        if ((*intf)->SetAlternateInterface(intf, 1) == KERN_SUCCESS) {
                            UInt8 numEp = 0;
                            (*intf)->GetNumEndpoints(intf, &numEp);
                            for (UInt8 p = 1; p <= numEp; p++) {
                                UInt8 dir = 0, num = 0, xfer = 0, interval = 0;
                                UInt16 maxPkt = 0;
                                (*intf)->GetPipeProperties(intf, p, &dir, &num, &xfer, &maxPkt, &interval);
                                if (xfer == kUSBIsoc) *outPipeRef = p;
                            }
                            result = intf;
                            (*plugIn)->Release(plugIn);
                            IOObjectRelease(svc);
                            break;
                        }
                        (*intf)->USBInterfaceClose(intf);
                    }
                }
                (*intf)->Release(intf);
            }
            (*plugIn)->Release(plugIn);
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return result;
}

static IOUSBDeviceInterface320 **find_ci2plus(io_service_t *outService) {
    *outService = 0;
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return NULL;
    int32_t vid = VID_YAMAHA, pid = PID_CI2PLUS;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidNum);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidNum);
    CFRelease(vidNum);
    CFRelease(pidNum);

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return NULL;
    io_service_t usbDev = IOIteratorNext(iter);
    IOObjectRelease(iter);
    if (!usbDev) return NULL;

    IOCFPlugInInterface **plugIn = NULL;
    SInt32 score = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(usbDev, kIOUSBDeviceUserClientTypeID,
                                                         kIOCFPlugInInterfaceID, &plugIn, &score);
    if (kr != KERN_SUCCESS || !plugIn) {
        IOObjectRelease(usbDev);
        return NULL;
    }

    IOUSBDeviceInterface320 **dev = NULL;
    (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plugIn)->Release(plugIn);
    if (!dev) {
        IOObjectRelease(usbDev);
        return NULL;
    }

    *outService = usbDev;
    return dev;
}

static void run_device_session(io_service_t usbSvc, IOUSBDeviceInterface320 **dev) {
    kern_return_t kr = (*dev)->USBDeviceOpen(dev);
    if (kr == kIOReturnExclusiveAccess) {
        /* Briefly wait if browser/app is probing newly-plugged device, then seize if still held */
        usleep(300000);
        kr = (*dev)->USBDeviceOpenSeize(dev);
    }
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ci2plusd: USBDeviceOpen failed: 0x%x\n", kr);
        return;
    }

    UInt8 curConf = 0;
    (*dev)->GetConfiguration(dev, &curConf);
    if (curConf != 1) {
        kr = (*dev)->SetConfiguration(dev, 1);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ci2plusd: SetConfiguration(1) failed: 0x%x\n", kr);
            (*dev)->USBDeviceClose(dev);
            return;
        }
        usleep(150000);
    }

    UInt8 outPipe = 0, inPipe = 0;
    IOUSBInterfaceInterface300 **outIntf = open_audio_interface(dev, 1, &outPipe);
    IOUSBInterfaceInterface300 **inIntf = open_audio_interface(dev, 2, &inPipe);
    if (!outIntf || !outPipe) {
        fprintf(stderr, "ci2plusd: failed to open OUT interface\n");
        if (outIntf) { (*outIntf)->USBInterfaceClose(outIntf); (*outIntf)->Release(outIntf); }
        if (inIntf) { (*inIntf)->USBInterfaceClose(inIntf); (*inIntf)->Release(inIntf); }
        (*dev)->USBDeviceClose(dev);
        return;
    }

    set_sample_rate(dev, 0x01, CI2_SAMPLE_RATE);
    if (inIntf) set_sample_rate(dev, 0x82, CI2_SAMPLE_RATE);

    gStreamLoop = CFRunLoopGetCurrent();
    CFRunLoopSourceRef outSrc = NULL, inSrc = NULL;
    (*outIntf)->CreateInterfaceAsyncEventSource(outIntf, &outSrc);
    CFRunLoopAddSource(gStreamLoop, outSrc, kCFRunLoopDefaultMode);
    if (inIntf && inPipe) {
        (*inIntf)->CreateInterfaceAsyncEventSource(inIntf, &inSrc);
        CFRunLoopAddSource(gStreamLoop, inSrc, kCFRunLoopDefaultMode);
    }

    /* Register unplug/termination notification */
    IONotificationPortRef notifyPort = IONotificationPortCreate(kIOMainPortDefault);
    io_object_t interestNotif = 0;
    CFRunLoopSourceRef notifySrc = NULL;
    if (notifyPort) {
        notifySrc = IONotificationPortGetRunLoopSource(notifyPort);
        CFRunLoopAddSource(gStreamLoop, notifySrc, kCFRunLoopDefaultMode);
        IOServiceAddInterestNotification(notifyPort, usbSvc, kIOGeneralInterest,
                                         device_interest_cb, NULL, &interestNotif);
    }

    /* 500ms watchdog timer so we can never hang on dead/dropped URBs */
    CFRunLoopTimerRef watchdog = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                                      CFAbsoluteTimeGetCurrent() + 0.5,
                                                      0.5, 0, 0, watchdog_timer_cb, NULL);
    CFRunLoopAddTimer(gStreamLoop, watchdog, kCFRunLoopDefaultMode);

    UInt64 busFrame = 0;
    AbsoluteTime atTime;
    (*outIntf)->GetBusFrameNumber(outIntf, &busFrame, &atTime);

    gNextOutFrame = busFrame + 32;
    gNextInFrame = busFrame + 32;
    gConsecOutErr = 0;
    gConsecInErr = 0;
    gSessionStopping = 0;
    gLastGoodTick = mach_absolute_time();
    gOutSynced = 0;
    gOutErrLp = 0.0;
    gOutFade = 0.0f;

    memset(gOutUrbs, 0, sizeof(gOutUrbs));
    memset(gInUrbs, 0, sizeof(gInUrbs));

    for (int i = 0; i < NUM_URBS; i++) {
        gOutUrbs[i].intf = outIntf;
        gOutUrbs[i].pipeRef = outPipe;
        gOutUrbs[i].buf = calloc(MS_PER_URB, BYTES_PER_MS);
        submit_out_urb(&gOutUrbs[i]);

        if (inIntf && inPipe) {
            gInUrbs[i].intf = inIntf;
            gInUrbs[i].pipeRef = inPipe;
            gInUrbs[i].buf = calloc(MS_PER_URB, IN_MAX_PKT);
            submit_in_urb(&gInUrbs[i]);
        }
    }

    if (!gSessionStopping) {
        atomic_store_explicit(&gShm->usb_connected, 1u, memory_order_release);
        fprintf(stderr, "ci2plusd: Steinberg CI2+ connected and streaming at 48kHz/24-bit!\n");
        CFRunLoopRun();
    }

    atomic_store_explicit(&gShm->usb_connected, 0u, memory_order_release);
    fprintf(stderr, "ci2plusd: Steinberg CI2+ session ended.\n");

    CFRunLoopTimerInvalidate(watchdog);
    CFRelease(watchdog);

    if (interestNotif) IOObjectRelease(interestNotif);
    if (notifySrc) CFRunLoopRemoveSource(gStreamLoop, notifySrc, kCFRunLoopDefaultMode);
    if (notifyPort) IONotificationPortDestroy(notifyPort);

    (*outIntf)->AbortPipe(outIntf, outPipe);
    if (inIntf && inPipe) (*inIntf)->AbortPipe(inIntf, inPipe);

    /* Drain any pending abort callbacks briefly */
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);

    if (outSrc) CFRunLoopRemoveSource(gStreamLoop, outSrc, kCFRunLoopDefaultMode);
    if (inSrc) CFRunLoopRemoveSource(gStreamLoop, inSrc, kCFRunLoopDefaultMode);
    gStreamLoop = NULL;

    (*outIntf)->SetAlternateInterface(outIntf, 0);
    (*outIntf)->USBInterfaceClose(outIntf);
    (*outIntf)->Release(outIntf);
    if (inIntf) {
        (*inIntf)->SetAlternateInterface(inIntf, 0);
        (*inIntf)->USBInterfaceClose(inIntf);
        (*inIntf)->Release(inIntf);
    }

    for (int i = 0; i < NUM_URBS; i++) {
        free(gOutUrbs[i].buf);
        free(gInUrbs[i].buf);
    }

    (*dev)->USBDeviceClose(dev);
}

int main(void) {
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    mach_timebase_info(&gTimebase);

    gShm = ci2_shm_open(1);
    if (!gShm) {
        perror("ci2plusd: ci2_shm_open failed");
        return 1;
    }

    fprintf(stderr, "ci2plusd: started, waiting for Steinberg CI2+ (0499:1502)...\n");

    while (!gQuit) {
        io_service_t usbSvc = 0;
        IOUSBDeviceInterface320 **dev = find_ci2plus(&usbSvc);
        if (dev) {
            run_device_session(usbSvc, dev);
            (*dev)->Release(dev);
            IOObjectRelease(usbSvc);
        } else {
            atomic_store_explicit(&gShm->usb_connected, 0u, memory_order_release);
        }
        if (!gQuit) usleep(500000);
    }

    atomic_store_explicit(&gShm->usb_connected, 0u, memory_order_release);
    fprintf(stderr, "ci2plusd: exiting cleanly.\n");
    return 0;
}
