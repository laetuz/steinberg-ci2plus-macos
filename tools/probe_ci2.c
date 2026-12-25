#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>

#define VID_YAMAHA 0x0499
#define PID_CI2PLUS 0x1502

static void dump_descriptors(const uint8_t *buf, size_t totalLen) {
    size_t pos = 0;
    while (pos + 2 <= totalLen) {
        uint8_t len = buf[pos];
        uint8_t type = buf[pos + 1];
        if (len == 0 || pos + len > totalLen) break;

        if (type == 0x02 && len >= 9) { // Configuration
            printf("Config: bConfigurationValue=%u, bNumInterfaces=%u, bmAttributes=0x%02x, MaxPower=%umA\n",
                   buf[pos + 5], buf[pos + 4], buf[pos + 7], buf[pos + 8] * 2);
        } else if (type == 0x04 && len >= 9) { // Interface
            printf("  Interface %u alt %u: class=0x%02x sub=0x%02x proto=0x%02x endpoints=%u\n",
                   buf[pos + 2], buf[pos + 3], buf[pos + 5], buf[pos + 6], buf[pos + 7], buf[pos + 4]);
        } else if (type == 0x05 && len >= 7) { // Endpoint
            uint8_t addr = buf[pos + 2];
            uint8_t attr = buf[pos + 3];
            uint16_t maxPkt = buf[pos + 4] | ((uint16_t)buf[pos + 5] << 8);
            uint8_t interval = buf[pos + 6];
            const char *dir = (addr & 0x80) ? "IN" : "OUT";
            const char *types[] = {"CTRL", "ISO", "BULK", "INT"};
            const char *syncs[] = {"None", "Async", "Adaptive", "Sync"};
            const char *usages[] = {"Data", "Feedback", "ImplicitFB", "Reserved"};
            printf("    Endpoint 0x%02x (%s): type=%s sync=%s usage=%s maxPkt=%u interval=%u",
                   addr, dir, types[attr & 3], syncs[(attr >> 2) & 3], usages[(attr >> 4) & 3],
                   maxPkt, interval);
            if (len >= 9) {
                printf(" bRefresh=%u bSynchAddress=0x%02x", buf[pos + 7], buf[pos + 8]);
            }
            printf("\n");
        } else if (type == 0x24) { // CS_INTERFACE
            printf("    CS_INTERFACE (len=%u):", len);
            for (size_t i = 2; i < len; i++) printf(" %02x", buf[pos + i]);
            // Try decoding UAC1 FORMAT_TYPE_I (subtype 0x02, formatType 0x01)
            if (len >= 11 && buf[pos + 2] == 0x02 && buf[pos + 3] == 0x01) {
                uint8_t ch = buf[pos + 4];
                uint8_t subFrame = buf[pos + 5];
                uint8_t bitRes = buf[pos + 6];
                uint8_t samFreqType = buf[pos + 7];
                printf("  [UAC1 PCM: %uch, %u-byte slot, %u-bit, samFreqType=%u:",
                       ch, subFrame, bitRes, samFreqType);
                if (samFreqType == 0 && len >= 14) {
                    uint32_t lo = buf[pos + 8] | (buf[pos + 9] << 8) | (buf[pos + 10] << 16);
                    uint32_t hi = buf[pos + 11] | (buf[pos + 12] << 8) | (buf[pos + 13] << 16);
                    printf(" %u..%u Hz", lo, hi);
                } else {
                    for (uint8_t s = 0; s < samFreqType && pos + 8 + (s + 1) * 3 <= totalLen && 8 + (s + 1) * 3 <= len; s++) {
                        uint32_t f = buf[pos + 8 + s * 3] | (buf[pos + 9 + s * 3] << 8) | (buf[pos + 10 + s * 3] << 16);
                        printf(" %uHz", f);
                    }
                }
                printf("]");
            }
            printf("\n");
        } else if (type == 0x25) { // CS_ENDPOINT
            printf("    CS_ENDPOINT (len=%u):", len);
            for (size_t i = 2; i < len; i++) printf(" %02x", buf[pos + i]);
            printf("\n");
        } else {
            printf("    Desc type=0x%02x (len=%u):", type, len);
            for (size_t i = 2; i < len; i++) printf(" %02x", buf[pos + i]);
            printf("\n");
        }
        pos += len;
    }
}

int main(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) {
        fprintf(stderr, "IOServiceMatching failed\n");
        return 1;
    }
    int32_t vid = VID_YAMAHA;
    int32_t pid = PID_CI2PLUS;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidNum);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidNum);
    CFRelease(vidNum);
    CFRelease(pidNum);

    io_iterator_t iter = 0;
    kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceGetMatchingServices failed: 0x%x\n", kr);
        return 1;
    }

    io_service_t usbDev = IOIteratorNext(iter);
    IOObjectRelease(iter);
    if (!usbDev) {
        fprintf(stderr, "Steinberg CI2+ (0499:1502) not found!\n");
        return 1;
    }

    IOCFPlugInInterface **plugIn = NULL;
    SInt32 score = 0;
    kr = IOCreatePlugInInterfaceForService(usbDev, kIOUSBDeviceUserClientTypeID,
                                           kIOCFPlugInInterfaceID, &plugIn, &score);
    IOObjectRelease(usbDev);
    if (kr != KERN_SUCCESS || !plugIn) {
        fprintf(stderr, "IOCreatePlugInInterfaceForService failed: 0x%x\n", kr);
        return 1;
    }

    IOUSBDeviceInterface320 **dev = NULL;
    HRESULT hr = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plugIn)->Release(plugIn);
    if (hr || !dev) {
        fprintf(stderr, "QueryInterface failed: 0x%x\n", (unsigned)hr);
        return 1;
    }

    UInt8 numConf = 0;
    kr = (*dev)->GetNumberOfConfigurations(dev, &numConf);
    printf("Found Steinberg CI2+! bNumConfigurations=%u (kr=0x%x)\n", numConf, kr);

    IOUSBConfigurationDescriptorPtr confDesc = NULL;
    kr = (*dev)->GetConfigurationDescriptorPtr(dev, 0, &confDesc);
    if (kr == KERN_SUCCESS && confDesc) {
        uint16_t totalLen = OSSwapLittleToHostInt16(confDesc->wTotalLength);
        printf("Configuration 0 wTotalLength=%u\n", totalLen);
        dump_descriptors((const uint8_t *)confDesc, totalLen);
    } else {
        fprintf(stderr, "GetConfigurationDescriptorPtr failed: 0x%x\n", kr);
    }

    kr = (*dev)->USBDeviceOpen(dev);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "USBDeviceOpen failed: 0x%x\n", kr);
        (*dev)->Release(dev);
        return 1;
    }

    UInt8 curConf = 0;
    (*dev)->GetConfiguration(dev, &curConf);
    printf("Current USB configuration before SetConfiguration: %u\n", curConf);

    if (confDesc) {
        kr = (*dev)->SetConfiguration(dev, confDesc->bConfigurationValue);
        printf("SetConfiguration(%u) returned: 0x%x (%s)\n",
               confDesc->bConfigurationValue, kr, kr == KERN_SUCCESS ? "SUCCESS!" : "FAILED");
        (*dev)->GetConfiguration(dev, &curConf);
        printf("Current USB configuration after SetConfiguration: %u\n", curConf);
    }

    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return 0;
}
