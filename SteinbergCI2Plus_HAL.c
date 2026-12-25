#include "ci2plus_shm.h"

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

/* UUIDs matching Info.plist */
#define kPlugIn_BundleID    "com.local.SteinbergCI2Plus.driver"
#define kDevice_UID         "SteinbergCI2Plus_UID_0499_1502"
#define kDevice_ModelUID    "SteinbergCI2Plus_ModelUID"
#define kDevice_Name        "Steinberg CI2+"
#define kDevice_Mfg         "Yamaha Steinberg"

/* Object IDs */
enum {
    kObjectID_PlugIn                = kAudioObjectPlugInObject, /* 1 */
    kObjectID_Device                = 2,
    kObjectID_Stream_Input          = 3,
    kObjectID_Stream_Output         = 4,
    kObjectID_Volume_Output_Master  = 5,
    kObjectID_Mute_Output_Master    = 6,
    kObjectID_Volume_Input_Master   = 7,
    kObjectID_Mute_Input_Master     = 8
};

#define kRingBufferFrames       16384u
#define kSafetyOffsetFrames     256u
#define kLatencyFrames          512u
#define kMinVolumeDB            (-60.0f)
#define kMaxVolumeDB            (0.0f)

static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gRefCount = 0;
static AudioServerPlugInHostRef gHost = NULL;
static CI2Shm *gShm = NULL;

static Float64 gHostTicksPerFrame = 0.0;
static UInt64 gAnchorHostTime = 0;
static UInt64 gTimeStampSeed = 1;
static UInt32 gIOClientCount = 0;
static int gDeviceVisible = 0;

/* Master Output / Input Volume & Mute */
static Float32 gOutVolumeScalar = 1.0f;
static Float32 gOutGain = 1.0f;
static UInt32 gOutMute = 0;

static Float32 gInVolumeScalar = 1.0f;
static Float32 gInGain = 1.0f;
static UInt32 gInMute = 0;

/* Input ring buffer drift tracking */
static double gInReadPos = 0.0;
static int gInSynced = 0;
static double gInErrLp = 0.0;

static Float32 scalar_to_db(Float32 s) {
    if (s <= 0.0f) return kMinVolumeDB;
    if (s >= 1.0f) return kMaxVolumeDB;
    return kMinVolumeDB + s * (kMaxVolumeDB - kMinVolumeDB);
}

static Float32 db_to_scalar(Float32 db) {
    if (db <= kMinVolumeDB) return 0.0f;
    if (db >= kMaxVolumeDB) return 1.0f;
    return (db - kMinVolumeDB) / (kMaxVolumeDB - kMinVolumeDB);
}

static Float32 scalar_to_gain(Float32 s) {
    if (s <= 0.0001f) return 0.0f;
    if (s >= 0.9999f) return 1.0f;
    return powf(10.0f, scalar_to_db(s) / 20.0f);
}

static void notify_property_changed(AudioObjectID objID, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
    if (!gHost) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        AudioObjectPropertyAddress addr = { sel, scope, kAudioObjectPropertyElementMain };
        gHost->PropertiesChanged(gHost, objID, 1, &addr);
    });
}

static void *monitor_thread_fn(void *arg) {
    (void)arg;
    uint32_t lastBeat = 0;
    int staleTicks = 0;
    while (1) {
        usleep(500000);
        if (!gShm) {
            gShm = ci2_shm_open(0);
        }
        int connected = 0;
        if (gShm) {
            uint32_t usb = atomic_load_explicit(&gShm->usb_connected, memory_order_acquire);
            uint32_t beat = atomic_load_explicit(&gShm->daemon_heartbeat, memory_order_relaxed);
            if (usb) {
                if (beat != lastBeat) {
                    lastBeat = beat;
                    staleTicks = 0;
                    connected = 1;
                } else {
                    staleTicks++;
                    connected = (staleTicks < 4);
                }
            } else {
                staleTicks = 4;
                connected = 0;
            }
        }
        pthread_mutex_lock(&gStateMutex);
        int changed = (connected != gDeviceVisible);
        gDeviceVisible = connected;
        pthread_mutex_unlock(&gStateMutex);

        if (changed) {
            notify_property_changed(kObjectID_PlugIn, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal);
            notify_property_changed(kObjectID_PlugIn, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal);
        }
    }
    return NULL;
}

static AudioStreamBasicDescription make_asbd(void) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate = (Float64)CI2_SAMPLE_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = CI2_CHANNELS * sizeof(Float32);
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = CI2_CHANNELS * sizeof(Float32);
    f.mChannelsPerFrame = CI2_CHANNELS;
    f.mBitsPerChannel = 32;
    return f;
}

/* Forward declaration of interface */
static AudioServerPlugInDriverInterface gDriverInterface;
static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

/* IUnknown */
static HRESULT STDMETHODCALLTYPE CI2_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    (void)inDriver;
    CFUUIDRef reqUUID = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!reqUUID) return E_NOINTERFACE;

    if (CFEqual(reqUUID, IUnknownUUID) || CFEqual(reqUUID, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&gStateMutex);
        gRefCount++;
        pthread_mutex_unlock(&gStateMutex);
        *outInterface = &gDriverInterfacePtr;
        CFRelease(reqUUID);
        return S_OK;
    }
    CFRelease(reqUUID);
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE CI2_AddRef(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    ULONG r = ++gRefCount;
    pthread_mutex_unlock(&gStateMutex);
    return r;
}

static ULONG STDMETHODCALLTYPE CI2_Release(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    ULONG r = (gRefCount > 0) ? --gRefCount : 0;
    pthread_mutex_unlock(&gStateMutex);
    return r;
}

/* Basic Operations */
static OSStatus STDMETHODCALLTYPE CI2_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gHost = inHost;

    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    Float64 ticksPerSec = ((Float64)tb.denom / (Float64)tb.numer) * 1000000000.0;
    gHostTicksPerFrame = ticksPerSec / (Float64)CI2_SAMPLE_RATE;

    gShm = ci2_shm_open(0);
    if (gShm) {
        gDeviceVisible = (atomic_load_explicit(&gShm->usb_connected, memory_order_acquire) != 0);
    }

    pthread_t thr;
    if (pthread_create(&thr, NULL, monitor_thread_fn, NULL) == 0) {
        pthread_detach(thr);
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                                   const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE CI2_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE CI2_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                      const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                         const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                                       UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                                     UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

/* Properties */
static Boolean has_plugin_prop(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
    }
}

static Boolean has_device_prop(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return true;
        default:
            return false;
    }
}

static Boolean has_stream_prop(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static Boolean has_volume_prop(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
    }
}

static Boolean has_mute_prop(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
    }
}

static Boolean STDMETHODCALLTYPE CI2_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                 pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
    (void)inDriver; (void)inClientProcessID;
    switch (inObjectID) {
        case kObjectID_PlugIn: return has_plugin_prop(inAddress);
        case kObjectID_Device: return has_device_prop(inAddress);
        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output: return has_stream_prop(inAddress);
        case kObjectID_Volume_Output_Master:
        case kObjectID_Volume_Input_Master: return has_volume_prop(inAddress);
        case kObjectID_Mute_Output_Master:
        case kObjectID_Mute_Input_Master: return has_mute_prop(inAddress);
        default: return false;
    }
}

static OSStatus STDMETHODCALLTYPE CI2_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                         pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                                         Boolean *outIsSettable) {
    (void)inDriver; (void)inClientProcessID;
    *outIsSettable = false;
    if (inObjectID == kObjectID_Volume_Output_Master || inObjectID == kObjectID_Volume_Input_Master) {
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
            inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) {
            *outIsSettable = true;
        }
    } else if (inObjectID == kObjectID_Mute_Output_Master || inObjectID == kObjectID_Mute_Input_Master) {
        if (inAddress->mSelector == kAudioBooleanControlPropertyValue) {
            *outIsSettable = true;
        }
    } else if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                                          UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    *outDataSize = 0;

    if (inObjectID == kObjectID_PlugIn) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner: *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle: *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                pthread_mutex_lock(&gStateMutex);
                *outDataSize = gDeviceVisible ? sizeof(AudioObjectID) : 0;
                pthread_mutex_unlock(&gStateMutex);
                return kAudioHardwareNoError;
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
                *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate:
                *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates:
                *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelsForStereo:
                *outDataSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelLayout:
                *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + CI2_CHANNELS * sizeof(AudioChannelDescription));
                return kAudioHardwareNoError;
            case kAudioDevicePropertyStreams:
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal) *outDataSize = 2 * sizeof(AudioObjectID);
                else if (inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput) *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyControlList:
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal) *outDataSize = 4 * sizeof(AudioObjectID);
                else if (inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput) *outDataSize = 2 * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal) *outDataSize = 6 * sizeof(AudioObjectID);
                else if (inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput) *outDataSize = 3 * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                *outDataSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Output_Master || inObjectID == kObjectID_Volume_Input_Master) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
            case kAudioLevelControlPropertyDecibelValue:
            case kAudioLevelControlPropertyConvertScalarToDecibels:
            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange:
                *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Output_Master || inObjectID == kObjectID_Mute_Input_Master) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
            case kAudioBooleanControlPropertyValue:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus STDMETHODCALLTYPE CI2_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                                      UInt32 inQualifierDataSize, const void *inQualifierData,
                                                      UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inClientProcessID;
    *outDataSize = 0;

    if (inObjectID == kObjectID_PlugIn) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioPlugInClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kAudioObjectUnknown; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer: *(CFStringRef *)outData = CFSTR(kDevice_Mfg); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioPlugInPropertyResourceBundle: *(CFStringRef *)outData = CFSTR(""); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                pthread_mutex_lock(&gStateMutex);
                if (gDeviceVisible && inDataSize >= sizeof(AudioObjectID)) {
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID);
                }
                pthread_mutex_unlock(&gStateMutex);
                return kAudioHardwareNoError;
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                AudioObjectID devID = kAudioObjectUnknown;
                if (inQualifierDataSize >= sizeof(CFStringRef) && inQualifierData) {
                    CFStringRef uid = *(const CFStringRef *)inQualifierData;
                    pthread_mutex_lock(&gStateMutex);
                    if (gDeviceVisible && uid && CFEqual(uid, CFSTR(kDevice_UID))) devID = kObjectID_Device;
                    pthread_mutex_unlock(&gStateMutex);
                }
                *(AudioObjectID *)outData = devID;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjectID_PlugIn; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyName: *(CFStringRef *)outData = CFSTR(kDevice_Name); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer: *(CFStringRef *)outData = CFSTR(kDevice_Mfg); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceUID: *(CFStringRef *)outData = CFSTR(kDevice_UID); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyModelUID: *(CFStringRef *)outData = CFSTR(kDevice_ModelUID); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioDevicePropertyTransportType: *(UInt32 *)outData = kAudioDeviceTransportTypeUSB; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices: *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioDevicePropertyClockDomain: *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsAlive: *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsRunning: {
                pthread_mutex_lock(&gStateMutex);
                *(UInt32 *)outData = (gIOClientCount > 0) ? 1 : 0;
                pthread_mutex_unlock(&gStateMutex);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyLatency: *(UInt32 *)outData = kLatencyFrames; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertySafetyOffset: *(UInt32 *)outData = kSafetyOffsetFrames; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyIsHidden: *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyZeroTimeStampPeriod: *(UInt32 *)outData = kRingBufferFrames; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate: *(Float64 *)outData = (Float64)CI2_SAMPLE_RATE; *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                AudioValueRange *r = (AudioValueRange *)outData;
                r->mMinimum = (Float64)CI2_SAMPLE_RATE;
                r->mMaximum = (Float64)CI2_SAMPLE_RATE;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                UInt32 *ch = (UInt32 *)outData;
                ch[0] = 1; ch[1] = 2;
                *outDataSize = 2 * sizeof(UInt32);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                UInt32 sz = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + CI2_CHANNELS * sizeof(AudioChannelDescription));
                if (inDataSize < sz) return kAudioHardwareBadPropertySizeError;
                AudioChannelLayout *lay = (AudioChannelLayout *)outData;
                memset(lay, 0, sz);
                lay->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                lay->mNumberChannelDescriptions = CI2_CHANNELS;
                lay->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                lay->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                *outDataSize = sz;
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyStreams: {
                AudioObjectID *ids = (AudioObjectID *)outData;
                UInt32 count = 0;
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeInput) {
                    if ((count + 1) * sizeof(AudioObjectID) <= inDataSize) ids[count++] = kObjectID_Stream_Input;
                }
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                    if ((count + 1) * sizeof(AudioObjectID) <= inDataSize) ids[count++] = kObjectID_Stream_Output;
                }
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyControlList: {
                AudioObjectID *ids = (AudioObjectID *)outData;
                UInt32 count = 0;
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                    if ((count + 2) * sizeof(AudioObjectID) <= inDataSize) {
                        ids[count++] = kObjectID_Volume_Output_Master;
                        ids[count++] = kObjectID_Mute_Output_Master;
                    }
                }
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeInput) {
                    if ((count + 2) * sizeof(AudioObjectID) <= inDataSize) {
                        ids[count++] = kObjectID_Volume_Input_Master;
                        ids[count++] = kObjectID_Mute_Input_Master;
                    }
                }
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyOwnedObjects: {
                AudioObjectID *ids = (AudioObjectID *)outData;
                UInt32 count = 0;
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeInput) {
                    if ((count + 3) * sizeof(AudioObjectID) <= inDataSize) {
                        ids[count++] = kObjectID_Stream_Input;
                        ids[count++] = kObjectID_Volume_Input_Master;
                        ids[count++] = kObjectID_Mute_Input_Master;
                    }
                }
                if (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                    if ((count + 3) * sizeof(AudioObjectID) <= inDataSize) {
                        ids[count++] = kObjectID_Stream_Output;
                        ids[count++] = kObjectID_Volume_Output_Master;
                        ids[count++] = kObjectID_Mute_Output_Master;
                    }
                }
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) {
        int isInput = (inObjectID == kObjectID_Stream_Input);
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioStreamPropertyIsActive: *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyDirection: *(UInt32 *)outData = isInput ? 1 : 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyTerminalType: *(UInt32 *)outData = isInput ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyStartingChannel: *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyLatency: *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *(AudioStreamBasicDescription *)outData = make_asbd();
                *outDataSize = sizeof(AudioStreamBasicDescription);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)outData;
                rd->mFormat = make_asbd();
                rd->mSampleRateRange.mMinimum = (Float64)CI2_SAMPLE_RATE;
                rd->mSampleRateRange.mMaximum = (Float64)CI2_SAMPLE_RATE;
                *outDataSize = sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Output_Master || inObjectID == kObjectID_Volume_Input_Master) {
        int isOut = (inObjectID == kObjectID_Volume_Output_Master);
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioLevelControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioVolumeControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioControlPropertyScope: *(AudioObjectPropertyScope *)outData = isOut ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioControlPropertyElement: *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
                pthread_mutex_lock(&gStateMutex);
                *(Float32 *)outData = isOut ? gOutVolumeScalar : gInVolumeScalar;
                pthread_mutex_unlock(&gStateMutex);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelValue:
                pthread_mutex_lock(&gStateMutex);
                *(Float32 *)outData = scalar_to_db(isOut ? gOutVolumeScalar : gInVolumeScalar);
                pthread_mutex_unlock(&gStateMutex);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange: {
                AudioValueRange *r = (AudioValueRange *)outData;
                r->mMinimum = kMinVolumeDB;
                r->mMaximum = kMaxVolumeDB;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioLevelControlPropertyConvertScalarToDecibels:
                *(Float32 *)outData = scalar_to_db(*(Float32 *)outData);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                *(Float32 *)outData = db_to_scalar(*(Float32 *)outData);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Output_Master || inObjectID == kObjectID_Mute_Input_Master) {
        int isOut = (inObjectID == kObjectID_Mute_Output_Master);
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioBooleanControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioMuteControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioControlPropertyScope: *(AudioObjectPropertyScope *)outData = isOut ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioControlPropertyElement: *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioBooleanControlPropertyValue:
                pthread_mutex_lock(&gStateMutex);
                *(UInt32 *)outData = isOut ? gOutMute : gInMute;
                pthread_mutex_unlock(&gStateMutex);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus STDMETHODCALLTYPE CI2_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                                      UInt32 inQualifierDataSize, const void *inQualifierData,
                                                      UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;

    if (inObjectID == kObjectID_Volume_Output_Master || inObjectID == kObjectID_Volume_Input_Master) {
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        Float32 s = 0.0f;
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue) {
            s = *(const Float32 *)inData;
            if (s < 0.0f) s = 0.0f;
            if (s > 1.0f) s = 1.0f;
        } else if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) {
            s = db_to_scalar(*(const Float32 *)inData);
        } else {
            return kAudioHardwareUnsupportedOperationError;
        }
        pthread_mutex_lock(&gStateMutex);
        if (inObjectID == kObjectID_Volume_Output_Master) {
            gOutVolumeScalar = s;
            gOutGain = scalar_to_gain(s);
        } else {
            gInVolumeScalar = s;
            gInGain = scalar_to_gain(s);
        }
        pthread_mutex_unlock(&gStateMutex);
        notify_property_changed(inObjectID, kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal);
        notify_property_changed(inObjectID, kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Mute_Output_Master || inObjectID == kObjectID_Mute_Input_Master) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        if (inAddress->mSelector != kAudioBooleanControlPropertyValue) return kAudioHardwareUnsupportedOperationError;
        UInt32 m = (*(const UInt32 *)inData) ? 1u : 0u;
        pthread_mutex_lock(&gStateMutex);
        if (inObjectID == kObjectID_Mute_Output_Master) gOutMute = m;
        else gInMute = m;
        pthread_mutex_unlock(&gStateMutex);
        notify_property_changed(inObjectID, kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 rate = *(const Float64 *)inData;
        return (fabs(rate - (Float64)CI2_SAMPLE_RATE) < 1.0) ? kAudioHardwareNoError : kAudioHardwareUnsupportedOperationError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

/* IO Operations */
static OSStatus STDMETHODCALLTYPE CI2_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount == 0) {
        gAnchorHostTime = mach_absolute_time();
        gTimeStampSeed++;
        gInSynced = 0;
        gInErrLp = 0.0;
        if (gShm) {
            atomic_fetch_add_explicit(&gShm->out_session_id, 1u, memory_order_release);
            atomic_store_explicit(&gShm->hal_io_running, 1u, memory_order_release);
        }
    }
    gIOClientCount++;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount > 0) {
        gIOClientCount--;
        if (gIOClientCount == 0 && gShm) {
            atomic_store_explicit(&gShm->hal_io_running, 0u, memory_order_release);
        }
    }
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                       UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    UInt64 now = mach_absolute_time();
    Float64 ticksPerPeriod = gHostTicksPerFrame * (Float64)kRingBufferFrames;
    UInt64 elapsed = (now > gAnchorHostTime) ? (now - gAnchorHostTime) : 0;
    UInt64 periods = (UInt64)((Float64)elapsed / ticksPerPeriod);

    *outSampleTime = (Float64)(periods * (UInt64)kRingBufferFrames);
    *outHostTime = gAnchorHostTime + (UInt64)((Float64)periods * ticksPerPeriod);
    *outSeed = gTimeStampSeed;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                        UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    if (inOperationID == kAudioServerPlugInIOOperationWriteMix ||
        inOperationID == kAudioServerPlugInIOOperationReadInput) {
        *outWillDo = true;
        *outWillDoInPlace = true;
    } else {
        *outWillDo = false;
        *outWillDoInPlace = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                       UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                                       const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                    AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                                    UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                                    void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inDriver; (void)inDeviceObjectID; (void)inStreamObjectID; (void)inClientID;
    (void)inIOCycleInfo; (void)ioSecondaryBuffer;

    if (!gShm || !ioMainBuffer) return kAudioHardwareNoError;

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        const Float32 *src = (const Float32 *)ioMainBuffer;
        Float32 gain = gOutMute ? 0.0f : gOutGain;

        uint64_t wpos = atomic_load_explicit(&gShm->out_write_pos, memory_order_relaxed);
        for (UInt32 i = 0; i < inIOBufferFrameSize; i++) {
            uint32_t m = (uint32_t)((wpos + i) & CI2_RING_MASK) * CI2_CHANNELS;
            gShm->out_buf[m + 0] = src[i * 2 + 0] * gain;
            gShm->out_buf[m + 1] = src[i * 2 + 1] * gain;
        }
        atomic_store_explicit(&gShm->out_write_pos, wpos + inIOBufferFrameSize, memory_order_release);
        atomic_store_explicit(&gShm->out_last_write_tick, mach_absolute_time(), memory_order_relaxed);
    } else if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        Float32 *dst = (Float32 *)ioMainBuffer;
        Float32 gain = gInMute ? 0.0f : gInGain;
        uint64_t wpos = atomic_load_explicit(&gShm->in_write_pos, memory_order_acquire);

        if (!gInSynced || (double)wpos - gInReadPos < (double)inIOBufferFrameSize + 8.0 || (double)wpos - gInReadPos > 4096.0) {
            if (wpos >= 960u) {
                gInReadPos = (double)(wpos - 960u);
                gInSynced = 1;
                gInErrLp = 0.0;
            } else {
                memset(dst, 0, inIOBufferFrameSize * CI2_CHANNELS * sizeof(Float32));
                return kAudioHardwareNoError;
            }
        }

        double avail = (double)wpos - gInReadPos;
        double err = avail - 960.0;
        gInErrLp += 0.01 * (err - gInErrLp);
        double adj = gInErrLp * 1.5e-6;
        if (adj > 0.0005) adj = 0.0005;
        if (adj < -0.0005) adj = -0.0005;
        double step = 1.0 + adj;

        for (UInt32 i = 0; i < inIOBufferFrameSize; i++) {
            if (gInReadPos + 1.0 < (double)wpos) {
                uint64_t idx0 = (uint64_t)gInReadPos;
                Float32 frac = (Float32)(gInReadPos - (double)idx0);
                uint32_t m0 = (uint32_t)(idx0 & CI2_RING_MASK) * CI2_CHANNELS;
                uint32_t m1 = (uint32_t)((idx0 + 1u) & CI2_RING_MASK) * CI2_CHANNELS;
                dst[i * 2 + 0] = (gShm->in_buf[m0 + 0] + frac * (gShm->in_buf[m1 + 0] - gShm->in_buf[m0 + 0])) * gain;
                dst[i * 2 + 1] = (gShm->in_buf[m0 + 1] + frac * (gShm->in_buf[m1 + 1] - gShm->in_buf[m0 + 1])) * gain;
                gInReadPos += step;
            } else {
                dst[i * 2 + 0] = 0.0f;
                dst[i * 2 + 1] = 0.0f;
            }
        }
        atomic_store_explicit(&gShm->in_read_pos, (uint64_t)gInReadPos, memory_order_release);
    }

    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE CI2_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                     UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                                     const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    CI2_QueryInterface,
    CI2_AddRef,
    CI2_Release,
    CI2_Initialize,
    CI2_CreateDevice,
    CI2_DestroyDevice,
    CI2_AddDeviceClient,
    CI2_RemoveDeviceClient,
    CI2_PerformDeviceConfigurationChange,
    CI2_AbortDeviceConfigurationChange,
    CI2_HasProperty,
    CI2_IsPropertySettable,
    CI2_GetPropertyDataSize,
    CI2_GetPropertyData,
    CI2_SetPropertyData,
    CI2_StartIO,
    CI2_StopIO,
    CI2_GetZeroTimeStamp,
    CI2_WillDoIOOperation,
    CI2_BeginIOOperation,
    CI2_DoIOOperation,
    CI2_EndIOOperation
};

__attribute__((visibility("default")))
void *SteinbergCI2Plus_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return &gDriverInterfacePtr;
    }
    return NULL;
}
