#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define VID_YAMAHA 0x0499
#define PID_CI2PLUS 0x1502

#define SAMPLE_RATE 48000
#define CHANNELS 2
#define BYTES_PER_SAMPLE 3
#define FRAMES_PER_MS (SAMPLE_RATE / 1000)          // 48
#define BYTES_PER_MS (FRAMES_PER_MS * CHANNELS * BYTES_PER_SAMPLE) // 288
#define MS_PER_URB 8
#define NUM_URBS 8
#define TEST_DURATION_MS 2500

typedef struct {
    IOUSBInterfaceInterface300 **intf;
    UInt8 pipeRef;
    UInt8 *buf;
    IOUSBIsocFrame frames[MS_PER_URB];
    int active;
} IsoUrb;

static IsoUrb gOutUrbs[NUM_URBS];
static IsoUrb gInUrbs[NUM_URBS];
static UInt64 gNextOutFrame = 0;
static UInt64 gNextInFrame = 0;
static int gOutSubmittedMs = 0;
static int gOutCompletedMs = 0;
static int gInCompletedMs = 0;
static int gOutErrors = 0;
static int gInErrors = 0;
static double gPhase = 0.0;
static int32_t gInPeak = 0;
static int gStopping = 0;

static void fill_sine_buffer(uint8_t *buf, int numFrames) {
    const double freq = 440.0;
    const double amp = 0.12 * 8388607.0; // -18 dBFS gentle tone
    const double phaseInc = 2.0 * M_PI * freq / (double)SAMPLE_RATE;

    for (int i = 0; i < numFrames; i++) {
        int32_t s = (int32_t)lrint(sin(gPhase) * amp);
        gPhase += phaseInc;
        if (gPhase >= 2.0 * M_PI) gPhase -= 2.0 * M_PI;

        // 24-bit little-endian stereo
        uint8_t b0 = (uint8_t)(s & 0xFF);
        uint8_t b1 = (uint8_t)((s >> 8) & 0xFF);
        uint8_t b2 = (uint8_t)((s >> 16) & 0xFF);
        int off = i * 6;
        buf[off + 0] = b0; buf[off + 1] = b1; buf[off + 2] = b2;
        buf[off + 3] = b0; buf[off + 4] = b1; buf[off + 5] = b2;
    }
}

static void submit_out_urb(IsoUrb *u);
static void submit_in_urb(IsoUrb *u);

static void out_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsoUrb *u = (IsoUrb *)refcon;
    u->active = 0;
    gOutCompletedMs += MS_PER_URB;
    if (result != kIOReturnSuccess) {
        gOutErrors++;
        if (gOutErrors <= 5) {
            fprintf(stderr, "OUT isoc error: 0x%x (fr0=0x%x act=%u)\n",
                    result, u->frames[0].frStatus, u->frames[0].frActCount);
        }
    }
    if (!gStopping && gOutSubmittedMs < TEST_DURATION_MS) {
        submit_out_urb(u);
    } else {
        int anyActive = 0;
        for (int i = 0; i < NUM_URBS; i++) {
            if (gOutUrbs[i].active) anyActive = 1;
        }
        if (!anyActive) {
            gStopping = 1;
            CFRunLoopStop(CFRunLoopGetCurrent());
        }
    }
}

static void submit_out_urb(IsoUrb *u) {
    fill_sine_buffer(u->buf, FRAMES_PER_MS * MS_PER_URB);
    for (int i = 0; i < MS_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = BYTES_PER_MS;
        u->frames[i].frActCount = 0;
    }
    UInt64 startFrame = gNextOutFrame;
    gNextOutFrame += MS_PER_URB;
    gOutSubmittedMs += MS_PER_URB;
    u->active = 1;
    IOReturn kr = (*u->intf)->WriteIsochPipeAsync(u->intf, u->pipeRef, u->buf,
                                                  startFrame, MS_PER_URB,
                                                  u->frames, out_callback, u);
    if (kr != kIOReturnSuccess) {
        u->active = 0;
        gOutErrors++;
        fprintf(stderr, "WriteIsochPipeAsync failed: 0x%x\n", kr);
    }
}

static void in_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsoUrb *u = (IsoUrb *)refcon;
    u->active = 0;
    gInCompletedMs += MS_PER_URB;
    if (result != kIOReturnSuccess) {
        gInErrors++;
        if (gInErrors <= 5) {
            fprintf(stderr, "IN isoc error: 0x%x (fr0=0x%x act=%u)\n",
                    result, u->frames[0].frStatus, u->frames[0].frActCount);
        }
    } else {
        for (int f = 0; f < MS_PER_URB; f++) {
            int bytes = u->frames[f].frActCount;
            uint8_t *p = u->buf + f * 294;
            for (int off = 0; off + 3 <= bytes; off += 3) {
                int32_t s = (int32_t)((uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16));
                if (s & 0x800000) s |= 0xFF000000;
                int32_t a = s < 0 ? -s : s;
                if (a > gInPeak) gInPeak = a;
            }
        }
    }
    if (!gStopping) {
        submit_in_urb(u);
    }
}

static void submit_in_urb(IsoUrb *u) {
    for (int i = 0; i < MS_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = 294;
        u->frames[i].frActCount = 0;
    }
    UInt64 startFrame = gNextInFrame;
    gNextInFrame += MS_PER_URB;
    u->active = 1;
    IOReturn kr = (*u->intf)->ReadIsochPipeAsync(u->intf, u->pipeRef, u->buf,
                                                 startFrame, MS_PER_URB,
                                                 u->frames, in_callback, u);
    if (kr != kIOReturnSuccess) {
        u->active = 0;
        gInErrors++;
        fprintf(stderr, "ReadIsochPipeAsync failed: 0x%x\n", kr);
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
    req.bRequest = 0x01; // SET_CUR
    req.wValue = 0x0100; // SAMPLING_FREQ_CONTROL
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
    kern_return_t kr = (*dev)->CreateInterfaceIterator(dev, &req, &iter);
    if (kr != KERN_SUCCESS) return NULL;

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
                    kr = (*intf)->USBInterfaceOpen(intf);
                    if (kr == KERN_SUCCESS) {
                        kr = (*intf)->SetAlternateInterface(intf, 1);
                        if (kr == KERN_SUCCESS) {
                            UInt8 numEp = 0;
                            (*intf)->GetNumEndpoints(intf, &numEp);
                            printf("Interface %u opened, alt 1 set, numEndpoints=%u\n", intfNum, numEp);
                            for (UInt8 p = 1; p <= numEp; p++) {
                                UInt8 dir = 0, num = 0, xfer = 0, interval = 0;
                                UInt16 maxPkt = 0;
                                (*intf)->GetPipeProperties(intf, p, &dir, &num, &xfer, &maxPkt, &interval);
                                printf("  Pipe %u: dir=%u ep=0x%02x xfer=%u maxPkt=%u interval=%u\n",
                                       p, dir, num, xfer, maxPkt, interval);
                                if (xfer == kUSBIsoc) {
                                    *outPipeRef = p;
                                }
                            }
                            result = intf;
                            (*plugIn)->Release(plugIn);
                            IOObjectRelease(svc);
                            break;
                        } else {
                            fprintf(stderr, "SetAlternateInterface(1) on intf %u failed: 0x%x\n", intfNum, kr);
                            (*intf)->USBInterfaceClose(intf);
                        }
                    } else {
                        fprintf(stderr, "USBInterfaceOpen on intf %u failed: 0x%x\n", intfNum, kr);
                    }
                    (*intf)->Release(intf);
                } else {
                    (*intf)->Release(intf);
                }
            }
            (*plugIn)->Release(plugIn);
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return result;
}

int main(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    int32_t vid = VID_YAMAHA, pid = PID_CI2PLUS;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidNum);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidNum);
    CFRelease(vidNum); CFRelease(pidNum);

    io_iterator_t iter = 0;
    IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    io_service_t usbDev = IOIteratorNext(iter);
    IOObjectRelease(iter);
    if (!usbDev) {
        fprintf(stderr, "Steinberg CI2+ not found\n");
        return 1;
    }

    IOCFPlugInInterface **plugIn = NULL;
    SInt32 score = 0;
    IOCreatePlugInInterfaceForService(usbDev, kIOUSBDeviceUserClientTypeID,
                                      kIOCFPlugInInterfaceID, &plugIn, &score);
    IOObjectRelease(usbDev);
    if (!plugIn) return 1;

    IOUSBDeviceInterface320 **dev = NULL;
    (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plugIn)->Release(plugIn);
    if (!dev) return 1;

    kern_return_t kr = (*dev)->USBDeviceOpen(dev);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "USBDeviceOpen failed: 0x%x\n", kr);
        return 1;
    }
    UInt8 curConf = 0;
    (*dev)->GetConfiguration(dev, &curConf);
    if (curConf != 1) {
        (*dev)->SetConfiguration(dev, 1);
    }

    UInt8 outPipe = 0, inPipe = 0;
    IOUSBInterfaceInterface300 **outIntf = open_audio_interface(dev, 1, &outPipe);
    IOUSBInterfaceInterface300 **inIntf = open_audio_interface(dev, 2, &inPipe);
    if (!outIntf || !outPipe) {
        fprintf(stderr, "Failed to open OUT audio interface\n");
        return 1;
    }

    kr = set_sample_rate(dev, 0x01, SAMPLE_RATE);
    printf("SET_CUR 48000Hz on EP 0x01: 0x%x\n", kr);
    if (inIntf) {
        kr = set_sample_rate(dev, 0x82, SAMPLE_RATE);
        printf("SET_CUR 48000Hz on EP 0x82: 0x%x\n", kr);
    }

    CFRunLoopSourceRef outSrc = NULL, inSrc = NULL;
    (*outIntf)->CreateInterfaceAsyncEventSource(outIntf, &outSrc);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), outSrc, kCFRunLoopDefaultMode);
    if (inIntf && inPipe) {
        (*inIntf)->CreateInterfaceAsyncEventSource(inIntf, &inSrc);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), inSrc, kCFRunLoopDefaultMode);
    }

    UInt64 busFrame = 0;
    AbsoluteTime atTime;
    kr = (*outIntf)->GetBusFrameNumber(outIntf, &busFrame, &atTime);
    printf("Starting 440Hz test tone for %.1fs at busFrame=%llu (kr=0x%x)...\n",
           TEST_DURATION_MS / 1000.0, busFrame, kr);

    gNextOutFrame = busFrame + 32;
    gNextInFrame = busFrame + 32;

    for (int i = 0; i < NUM_URBS; i++) {
        gOutUrbs[i].intf = outIntf;
        gOutUrbs[i].pipeRef = outPipe;
        gOutUrbs[i].buf = calloc(MS_PER_URB, BYTES_PER_MS);
        submit_out_urb(&gOutUrbs[i]);

        if (inIntf && inPipe) {
            gInUrbs[i].intf = inIntf;
            gInUrbs[i].pipeRef = inPipe;
            gInUrbs[i].buf = calloc(MS_PER_URB, 294);
            submit_in_urb(&gInUrbs[i]);
        }
    }

    CFRunLoopRun();

    printf("Done! OUT completed=%dms errors=%d | IN completed=%dms errors=%d peak=%d/8388607\n",
           gOutCompletedMs, gOutErrors, gInCompletedMs, gInErrors, gInPeak);

    (*outIntf)->SetAlternateInterface(outIntf, 0);
    (*outIntf)->USBInterfaceClose(outIntf);
    (*outIntf)->Release(outIntf);
    if (inIntf) {
        (*inIntf)->SetAlternateInterface(inIntf, 0);
        (*inIntf)->USBInterfaceClose(inIntf);
        (*inIntf)->Release(inIntf);
    }
    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return 0;
}
