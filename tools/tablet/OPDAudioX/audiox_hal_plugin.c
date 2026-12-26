// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Minimal, lock-free CoreAudio AudioServerPlugIn ("OPDAudioX.driver").
// Publishes virtual output device "OPPO Pad Mini Speakers (OplusAudioX)"
// (48 kHz, 2-ch float32, native macOS Volume + Mute controls) and streams
// mixed audio into a lock-free shared-memory ring consumed by opd-audioxd.
// Zero ELF code, zero malloc, zero locks, and zero syscalls on the RT audio thread.

#include "audiox_shm.h"

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    kObjectID_PlugIn               = kAudioObjectPlugInObject, // 1
    kObjectID_Device               = 2,
    kObjectID_Stream_Output        = 3,
    kObjectID_Volume_Output_Master = 4,
    kObjectID_Mute_Output_Master   = 5,
};

#define kRingClockPeriodFrames 4800u // 100 ms per zero-timestamp wrap
#define kMinVolumeDb           (-72.0f)
#define kMaxVolumeDb           (0.0f)

static AudioServerPlugInHostRef g_host = NULL;
static pthread_mutex_t          g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t                 g_refcount = 1;

static OpdAudioxShm *g_shm = NULL;
static int           g_shm_fd = -1;

static uint32_t g_io_users = 0;
static uint64_t g_anchor_host_time = 0;
static double   g_host_ticks_per_frame = 0.0;
static uint64_t g_timestamp_seed = 1;

static float    g_vol_scalar = 0.75f; // default 75% (vol_idx=12 -> lvl4)
static uint32_t g_muted = 0;

static uint32_t float_to_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float scalar_to_db(float s) {
    if (s <= 0.0f) return kMinVolumeDb;
    if (s >= 1.0f) return kMaxVolumeDb;
    return kMinVolumeDb + s * (kMaxVolumeDb - kMinVolumeDb);
}

static float db_to_scalar(float db) {
    if (db <= kMinVolumeDb) return 0.0f;
    if (db >= kMaxVolumeDb) return 1.0f;
    return (db - kMinVolumeDb) / (kMaxVolumeDb - kMinVolumeDb);
}

static void shm_init_once(void) {
    if (g_shm) return;
    int fd = open(OPD_AUDIOX_SHM_PATH, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return;
    fchmod(fd, 0666);
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(OpdAudioxShm)) {
        if (ftruncate(fd, (off_t)sizeof(OpdAudioxShm)) != 0) {
            close(fd);
            return;
        }
    }
    void *p = mmap(NULL, sizeof(OpdAudioxShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        close(fd);
        return;
    }
    OpdAudioxShm *shm = (OpdAudioxShm *)p;
    if (shm->magic != OPD_AUDIOX_SHM_MAGIC || shm->version != OPD_AUDIOX_SHM_VERSION) {
        memset(shm, 0, sizeof(*shm));
        shm->magic = OPD_AUDIOX_SHM_MAGIC;
        shm->version = OPD_AUDIOX_SHM_VERSION;
        shm->sample_rate = OPD_AUDIOX_SAMPLE_RATE;
        shm->channels = OPD_AUDIOX_CHANNELS;
        shm->ring_frames = OPD_AUDIOX_RING_FRAMES;
        atomic_store(&shm->vol_scalar_bits, float_to_bits(g_vol_scalar));
        atomic_store(&shm->muted, g_muted);
        atomic_store(&shm->vol_seq, 1u);
    } else {
        uint32_t vb = atomic_load(&shm->vol_scalar_bits);
        float vf = 0.75f;
        memcpy(&vf, &vb, sizeof(vf));
        if (vf >= 0.0f && vf <= 1.0f) g_vol_scalar = vf;
        g_muted = atomic_load(&shm->muted) ? 1u : 0u;
    }
    g_shm_fd = fd;
    g_shm = shm;
}

static void compute_clock_constants(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ns_per_tick = (double)tb.numer / (double)tb.denom;
    double ticks_per_sec = 1e9 / ns_per_tick;
    g_host_ticks_per_frame = ticks_per_sec / (double)OPD_AUDIOX_SAMPLE_RATE;
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------
static HRESULT OPDAudioX_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!req) return E_NOINTERFACE;
    int match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (match) {
        g_refcount++;
        *outInterface = inDriver;
        return S_OK;
    }
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG OPDAudioX_AddRef(void *inDriver) {
    (void)inDriver;
    return ++g_refcount;
}

static ULONG OPDAudioX_Release(void *inDriver) {
    (void)inDriver;
    if (g_refcount > 1) --g_refcount;
    return g_refcount;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
static OSStatus OPDAudioX_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    g_host = inHost;
    compute_clock_constants();
    shm_init_once();
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                       const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus OPDAudioX_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus OPDAudioX_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                          const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                             const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                           AudioObjectID inDeviceObjectID,
                                                           UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                         AudioObjectID inDeviceObjectID,
                                                         UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

// ---------------------------------------------------------------------------
// Property Queries
// ---------------------------------------------------------------------------
static Boolean OPDAudioX_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                     pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress) return false;
    AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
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

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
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
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyIcon:
            return true;
        default:
            return false;
        }
    }

    if (inObjectID == kObjectID_Stream_Output) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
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

    if (inObjectID == kObjectID_Volume_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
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

    if (inObjectID == kObjectID_Mute_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
        }
    }
    return false;
}

static OSStatus OPDAudioX_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                             pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                             Boolean *outIsSettable) {
    (void)inDriver; (void)inClientProcessID;
    *outIsSettable = false;
    if (!inAddress) return kAudioHardwareIllegalOperationError;
    if (inObjectID == kObjectID_Volume_Output_Master &&
        (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
         inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outIsSettable = true;
    } else if (inObjectID == kObjectID_Mute_Output_Master &&
               inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

static void fill_stream_desc(AudioStreamBasicDescription *asbd) {
    memset(asbd, 0, sizeof(*asbd));
    asbd->mSampleRate       = (Float64)OPD_AUDIOX_SAMPLE_RATE;
    asbd->mFormatID         = kAudioFormatLinearPCM;
    asbd->mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd->mBytesPerPacket   = 8;
    asbd->mFramesPerPacket  = 1;
    asbd->mBytesPerFrame    = 8;
    asbd->mChannelsPerFrame = 2;
    asbd->mBitsPerChannel   = 32;
}

static OSStatus OPDAudioX_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                              pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                              UInt32 inQualifierDataSize, const void *inQualifierData,
                                              UInt32 *outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    AudioObjectPropertySelector sel = inAddress->mSelector;
    AudioObjectPropertyScope scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
            *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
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
        case kAudioDevicePropertyIcon:
            *outDataSize = sizeof(CFURLRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = (scope == kAudioObjectPropertyScopeInput) ? 0 : 3 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            *outDataSize = (scope == kAudioObjectPropertyScopeInput) ? 0 : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outDataSize = (scope == kAudioObjectPropertyScopeInput) ? 0 : 2 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *outDataSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Output) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outDataSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
            *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange:
            *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus OPDAudioX_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                          UInt32 inQualifierDataSize, const void *inQualifierData,
                                          UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inClientProcessID;
    AudioObjectPropertySelector sel = inAddress->mSelector;
    AudioObjectPropertyScope scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioPlugInClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kAudioObjectUnknown; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("OPD2515"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID res = kAudioObjectUnknown;
            if (inQualifierDataSize == sizeof(CFStringRef) && inQualifierData) {
                CFStringRef uid = *(const CFStringRef *)inQualifierData;
                if (uid && CFEqual(uid, CFSTR(OPD_AUDIOX_PLUGIN_UID))) res = kObjectID_Device;
            }
            *(AudioObjectID *)outData = res; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        }
        case kAudioPlugInPropertyResourceBundle:
            *(CFStringRef *)outData = CFSTR(""); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_PlugIn; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR(OPD_AUDIOX_PLUGIN_NAME); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("OPD2515"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR(OPD_AUDIOX_PLUGIN_UID); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("org.unixnu.opd2515.audiox.model"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            *(UInt32 *)outData = (g_io_users > 0) ? 1u : 0u; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = (scope == kAudioObjectPropertyScopeInput) ? 0u : 1u;
            *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = 480u; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 240u; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0u; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = kRingClockPeriodFrames; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyIcon:
            *(CFURLRef *)outData = NULL; *outDataSize = sizeof(CFURLRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (scope == kAudioObjectPropertyScopeInput) { *outDataSize = 0; return kAudioHardwareNoError; }
            if (inDataSize >= 3 * sizeof(AudioObjectID)) {
                AudioObjectID *ids = (AudioObjectID *)outData;
                ids[0] = kObjectID_Stream_Output;
                ids[1] = kObjectID_Volume_Output_Master;
                ids[2] = kObjectID_Mute_Output_Master;
                *outDataSize = 3 * sizeof(AudioObjectID);
            } else { *outDataSize = 0; }
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (scope == kAudioObjectPropertyScopeInput) { *outDataSize = 0; return kAudioHardwareNoError; }
            *(AudioObjectID *)outData = kObjectID_Stream_Output;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            if (scope == kAudioObjectPropertyScopeInput) { *outDataSize = 0; return kAudioHardwareNoError; }
            if (inDataSize >= 2 * sizeof(AudioObjectID)) {
                AudioObjectID *ids = (AudioObjectID *)outData;
                ids[0] = kObjectID_Volume_Output_Master;
                ids[1] = kObjectID_Mute_Output_Master;
                *outDataSize = 2 * sizeof(AudioObjectID);
            } else { *outDataSize = 0; }
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *(Float64 *)outData = (Float64)OPD_AUDIOX_SAMPLE_RATE; *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = { (Float64)OPD_AUDIOX_SAMPLE_RATE, (Float64)OPD_AUDIOX_SAMPLE_RATE };
            *(AudioValueRange *)outData = r; *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            UInt32 *ch = (UInt32 *)outData;
            ch[0] = 1; ch[1] = 2; *outDataSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            AudioChannelLayout *cl = (AudioChannelLayout *)outData;
            memset(cl, 0, inDataSize);
            cl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            cl->mNumberChannelDescriptions = 2;
            cl->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            cl->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Output) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection:
            *(UInt32 *)outData = 0; /* 0 = output */ *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType:
            *(UInt32 *)outData = kAudioStreamTerminalTypeSpeaker; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            fill_stream_desc((AudioStreamBasicDescription *)outData);
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)outData;
            fill_stream_desc(&rd->mFormat);
            rd->mSampleRateRange.mMinimum = (Float64)OPD_AUDIOX_SAMPLE_RATE;
            rd->mSampleRateRange.mMaximum = (Float64)OPD_AUDIOX_SAMPLE_RATE;
            *outDataSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioLevelControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioVolumeControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            *(Float32 *)outData = g_vol_scalar; *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            *(Float32 *)outData = scalar_to_db(g_vol_scalar); *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = { kMinVolumeDb, kMaxVolumeDb };
            *(AudioValueRange *)outData = r; *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
            Float32 s = *(Float32 *)outData;
            *(Float32 *)outData = scalar_to_db(s); *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
            Float32 db = *(Float32 *)outData;
            *(Float32 *)outData = db_to_scalar(db); *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioBooleanControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioMuteControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            *(UInt32 *)outData = g_muted; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus OPDAudioX_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                          UInt32 inQualifierDataSize, const void *inQualifierData,
                                          UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !inData) return kAudioHardwareIllegalOperationError;

    if (inObjectID == kObjectID_Volume_Output_Master) {
        if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        float v = *(const Float32 *)inData;
        if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) v = db_to_scalar(v);
        else if (inAddress->mSelector != kAudioLevelControlPropertyScalarValue) return kAudioHardwareUnknownPropertyError;
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;

        pthread_mutex_lock(&g_state_lock);
        g_vol_scalar = v;
        if (g_shm) {
            atomic_store_explicit(&g_shm->vol_scalar_bits, float_to_bits(v), memory_order_release);
            atomic_fetch_add_explicit(&g_shm->vol_seq, 1u, memory_order_release);
        }
        pthread_mutex_unlock(&g_state_lock);

        if (g_host) {
            AudioObjectPropertyAddress addrs[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            };
            g_host->PropertiesChanged(g_host, kObjectID_Volume_Output_Master, 2, addrs);
        }
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Mute_Output_Master && inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        uint32_t m = (*(const UInt32 *)inData) ? 1u : 0u;
        pthread_mutex_lock(&g_state_lock);
        g_muted = m;
        if (g_shm) {
            atomic_store_explicit(&g_shm->muted, m, memory_order_release);
            atomic_fetch_add_explicit(&g_shm->vol_seq, 1u, memory_order_release);
        }
        pthread_mutex_unlock(&g_state_lock);

        if (g_host) {
            AudioObjectPropertyAddress addr = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            g_host->PropertiesChanged(g_host, kObjectID_Mute_Output_Master, 1, &addr);
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

// ---------------------------------------------------------------------------
// Real-Time IO Operations (ZERO locks / malloc / syscalls on RT thread)
// ---------------------------------------------------------------------------
static OSStatus OPDAudioX_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    pthread_mutex_lock(&g_state_lock);
    shm_init_once();
    if (g_io_users == 0) {
        g_anchor_host_time = mach_absolute_time();
        g_timestamp_seed++;
        if (g_shm) {
            atomic_fetch_add_explicit(&g_shm->io_gen, 1u, memory_order_release);
            atomic_store_explicit(&g_shm->io_running, 1u, memory_order_release);
        }
    }
    g_io_users++;
    pthread_mutex_unlock(&g_state_lock);
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    pthread_mutex_lock(&g_state_lock);
    if (g_io_users > 0) g_io_users--;
    if (g_io_users == 0 && g_shm) {
        atomic_store_explicit(&g_shm->io_running, 0u, memory_order_release);
    }
    pthread_mutex_unlock(&g_state_lock);
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                           UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime,
                                           UInt64 *outSeed) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    uint64_t now = mach_absolute_time();
    double ticks_per_period = g_host_ticks_per_frame * (double)kRingClockPeriodFrames;
    uint64_t elapsed = (now >= g_anchor_host_time) ? (now - g_anchor_host_time) : 0;
    uint64_t periods = (uint64_t)((double)elapsed / ticks_per_period);
    *outSampleTime = (Float64)(periods * (uint64_t)kRingClockPeriodFrames);
    *outHostTime = g_anchor_host_time + (uint64_t)((double)periods * ticks_per_period);
    *outSeed = g_timestamp_seed;
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                            UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo,
                                            Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        *outWillDo = true;
        *outWillDoInPlace = true;
    } else {
        *outWillDo = false;
        *outWillDoInPlace = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                           UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                           const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                        AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                        UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                        void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inDriver; (void)inDeviceObjectID; (void)inStreamObjectID;
    (void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
    if (inOperationID == kAudioServerPlugInIOOperationWriteMix && g_shm && ioMainBuffer && inIOBufferFrameSize > 0) {
        const float *src = (const float *)ioMainBuffer;
        uint64_t wr = atomic_load_explicit(&g_shm->write_frames, memory_order_relaxed);
        uint32_t remain = inIOBufferFrameSize;
        uint32_t src_off = 0;
        while (remain > 0) {
            uint32_t idx = (uint32_t)(wr & OPD_AUDIOX_RING_MASK);
            uint32_t chunk = OPD_AUDIOX_RING_FRAMES - idx;
            if (chunk > remain) chunk = remain;
            memcpy(&g_shm->pcm[idx * OPD_AUDIOX_CHANNELS],
                   &src[src_off * OPD_AUDIOX_CHANNELS],
                   (size_t)chunk * OPD_AUDIOX_CHANNELS * sizeof(float));
            wr += chunk;
            src_off += chunk;
            remain -= chunk;
        }
        atomic_store_explicit(&g_shm->write_frames, wr, memory_order_release);
    }
    return kAudioHardwareNoError;
}

static OSStatus OPDAudioX_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                         UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                         const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface g_driver_iface = {
    NULL,
    OPDAudioX_QueryInterface,
    OPDAudioX_AddRef,
    OPDAudioX_Release,
    OPDAudioX_Initialize,
    OPDAudioX_CreateDevice,
    OPDAudioX_DestroyDevice,
    OPDAudioX_AddDeviceClient,
    OPDAudioX_RemoveDeviceClient,
    OPDAudioX_PerformDeviceConfigurationChange,
    OPDAudioX_AbortDeviceConfigurationChange,
    OPDAudioX_HasProperty,
    OPDAudioX_IsPropertySettable,
    OPDAudioX_GetPropertyDataSize,
    OPDAudioX_GetPropertyData,
    OPDAudioX_SetPropertyData,
    OPDAudioX_StartIO,
    OPDAudioX_StopIO,
    OPDAudioX_GetZeroTimeStamp,
    OPDAudioX_WillDoIOOperation,
    OPDAudioX_BeginIOOperation,
    OPDAudioX_DoIOOperation,
    OPDAudioX_EndIOOperation,
};

static AudioServerPlugInDriverInterface *g_driver_ptr = &g_driver_iface;

__attribute__((visibility("default")))
void *OPDAudioX_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (inRequestedTypeUUID && CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return &g_driver_ptr;
    }
    return NULL;
}
