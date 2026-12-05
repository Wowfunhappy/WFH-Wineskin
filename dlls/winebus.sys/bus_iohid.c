/*  Bus like function for mac HID devices
 *
 * Copyright 2016 CodeWeavers, Aric Stewart
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <sys/types.h>

#ifdef __APPLE__
#define DWORD UInt32
#define LPDWORD UInt32*
#define LONG SInt32
#define LPLONG SInt32*
#define E_PENDING __carbon_E_PENDING
#define ULONG __carbon_ULONG
#define E_INVALIDARG __carbon_E_INVALIDARG
#define E_OUTOFMEMORY __carbon_E_OUTOFMEMORY
#define E_HANDLE __carbon_E_HANDLE
#define E_ACCESSDENIED __carbon_E_ACCESSDENIED
#define E_UNEXPECTED __carbon_E_UNEXPECTED
#define E_FAIL __carbon_E_FAIL
#define E_ABORT __carbon_E_ABORT
#define E_POINTER __carbon_E_POINTER
#define E_NOINTERFACE __carbon_E_NOINTERFACE
#define E_NOTIMPL __carbon_E_NOTIMPL
#define S_FALSE __carbon_S_FALSE
#define S_OK __carbon_S_OK
#define HRESULT_FACILITY __carbon_HRESULT_FACILITY
#define IS_ERROR __carbon_IS_ERROR
#define FAILED __carbon_FAILED
#define SUCCEEDED __carbon_SUCCEEDED
#define MAKE_HRESULT __carbon_MAKE_HRESULT
#define HRESULT __carbon_HRESULT
#define STDMETHODCALLTYPE __carbon_STDMETHODCALLTYPE
#define PAGE_SHIFT __carbon_PAGE_SHIFT
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <ForceFeedback/ForceFeedback.h>
#undef ULONG
#undef E_INVALIDARG
#undef E_OUTOFMEMORY
#undef E_HANDLE
#undef E_ACCESSDENIED
#undef E_UNEXPECTED
#undef E_FAIL
#undef E_ABORT
#undef E_POINTER
#undef E_NOINTERFACE
#undef E_NOTIMPL
#undef S_FALSE
#undef S_OK
#undef HRESULT_FACILITY
#undef IS_ERROR
#undef FAILED
#undef SUCCEEDED
#undef MAKE_HRESULT
#undef HRESULT
#undef STDMETHODCALLTYPE
#undef DWORD
#undef LPDWORD
#undef LONG
#undef LPLONG
#undef E_PENDING
#undef PAGE_SHIFT
#endif /* __APPLE__ */

#include <pthread.h>
#include <dlfcn.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "winioctl.h"
#include "ddk/wdm.h"
#include "ddk/hidtypes.h"
#include "hidusage.h"
#include "wine/debug.h"

#include "unix_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(hid);
#ifdef __APPLE__

const char *debugstr_cf(CFTypeRef t)
{
    CFStringRef s;
    const char* ret;

    if (!t) return "(null)";

    if (CFGetTypeID(t) == CFStringGetTypeID())
        s = CFStringCreateWithFormat(NULL, NULL, CFSTR("\"%@\""), t);
    else
        s = CFCopyDescription(t);
    ret = CFStringGetCStringPtr(s, kCFStringEncodingUTF8);
    if (ret) ret = __wine_dbg_strdup(ret);
    if (!ret)
    {
        char buf[300];
        CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
        ret = __wine_dbg_strdup(buf);
    }
    CFRelease(s);
    return ret;
}

static pthread_mutex_t iohid_cs = PTHREAD_MUTEX_INITIALIZER;

static IOHIDManagerRef hid_manager;
static CFRunLoopRef run_loop;
static struct list event_queue = LIST_INIT(event_queue);
static struct list device_list = LIST_INIT(device_list);
static const struct bus_options *options;

struct iohid_device
{
    struct unix_device unix_device;
    IOHIDDeviceRef device; /* WINESKIN: a reference of its own, released with the device */
    uint8_t *buffer;
    /* WINESKIN: the HID manager reported the device removed: its input callback is unregistered and the device
       closed (handle_RemovalCallback()) */
    BOOL removed;
    /* WINESKIN: rumble through macOS's force feedback interface (see iohid_haptics_descriptor()): the device and
       its one effect, the kind of effect it plays, the report ID of the haptics reports added to the descriptor (0
       for none), whether the device's own reports got report ID 1, and the input report with that ID */
    FFDeviceObjectReference ff_device;
    FFEffectObjectReference ff_effect;
    enum { FF_KIND_NONE, FF_KIND_CUSTOM, FF_KIND_CONSTANT, FF_KIND_SINE } ff_kind;
    BYTE haptics_report;
    BOOL report_id_added;
    uint8_t *id_buffer;
};

static inline struct iohid_device *impl_from_unix_device(struct unix_device *iface)
{
    return CONTAINING_RECORD(iface, struct iohid_device, unix_device);
}

static struct iohid_device *find_device_from_iohid(IOHIDDeviceRef IOHIDDevice)
{
    struct iohid_device *impl;

    LIST_FOR_EACH_ENTRY(impl, &device_list, struct iohid_device, unix_device.entry)
        if (impl->device == IOHIDDevice) return impl;

    return NULL;
}

static void CFStringToWSTR(CFStringRef cstr, LPWSTR wstr, int length)
{
    int len = min(CFStringGetLength(cstr), length - 1);
    CFStringGetCharacters(cstr, CFRangeMake(0, len), (UniChar*)wstr);
    wstr[len] = 0;
}

static DWORD CFNumberToDWORD(CFNumberRef num)
{
    int dwNum = 0;
    if (num)
        CFNumberGetValue(num, kCFNumberIntType, &dwNum);
    return dwNum;
}

/* WINESKIN: rumble through macOS's force feedback interface (ForceFeedback.framework, loaded when first needed).
 * A game's rumble (XInput, which reads the haptics collections hid_device_add_haptics() describes) reaches a pad of
 * this bus as the device's own report descriptor with those collections added (rumble and buzz: the pad's low and
 * high frequency motors) and output reports that winebus answers itself, with a force feedback effect on the pad:
 * where the device's force feedback plug-in plays custom forces on two axes, one of two channels, the first the low
 * frequency motor's level and the second the high frequency one's (the axes' order of the Xbox 360 pads' plug-ins
 * on macOS); otherwise a constant force, or a sine, of the greater level. The effect plays until the levels
 * change, as XInput's do. A descriptor without report IDs gets ID 1 for the device's own reports, which winebus
 * adds to their input reports and takes off the reports it sends to the device. */
static struct
{
    BOOL loaded;
    HRESULT (*FFIsForceFeedback)(io_service_t);
    HRESULT (*FFCreateDevice)(io_service_t, FFDeviceObjectReference *);
    HRESULT (*FFReleaseDevice)(FFDeviceObjectReference);
    HRESULT (*FFDeviceGetForceFeedbackCapabilities)(FFDeviceObjectReference, FFCAPABILITIES *);
    HRESULT (*FFDeviceSendForceFeedbackCommand)(FFDeviceObjectReference, FFCommandFlag);
    HRESULT (*FFDeviceCreateEffect)(FFDeviceObjectReference, CFUUIDRef, FFEFFECT *, FFEffectObjectReference *);
    HRESULT (*FFDeviceReleaseEffect)(FFDeviceObjectReference, FFEffectObjectReference);
    HRESULT (*FFEffectSetParameters)(FFEffectObjectReference, FFEFFECT *, FFEffectParameterFlag);
    HRESULT (*FFEffectStart)(FFEffectObjectReference, UInt32, FFEffectStartFlag);
    HRESULT (*FFEffectStop)(FFEffectObjectReference);
} ff;

static BOOL load_force_feedback(void)
{
    static BOOL tried;
    void *lib;

    if (tried) return ff.loaded;
    tried = TRUE;
    if (!(lib = dlopen("/System/Library/Frameworks/ForceFeedback.framework/ForceFeedback", RTLD_NOW)))
    {
        WARN("No ForceFeedback.framework: %s\n", dlerror());
        return FALSE;
    }
#define LOAD_FUNC(f) if (!(ff.f = dlsym(lib, #f))) { WARN("No " #f "\n"); return FALSE; }
    LOAD_FUNC(FFIsForceFeedback)
    LOAD_FUNC(FFCreateDevice)
    LOAD_FUNC(FFReleaseDevice)
    LOAD_FUNC(FFDeviceGetForceFeedbackCapabilities)
    LOAD_FUNC(FFDeviceSendForceFeedbackCommand)
    LOAD_FUNC(FFDeviceCreateEffect)
    LOAD_FUNC(FFDeviceReleaseEffect)
    LOAD_FUNC(FFEffectSetParameters)
    LOAD_FUNC(FFEffectStart)
    LOAD_FUNC(FFEffectStop)
#undef LOAD_FUNC
    return (ff.loaded = TRUE);
}

/* Opens the device's force feedback interface, if it has one, and picks the effect that plays its rumble. */
static void iohid_open_force_feedback(struct iohid_device *impl)
{
    io_service_t service = IOHIDDeviceGetService(impl->device);
    FFCAPABILITIES caps;
    HRESULT hr;

    if (!service || !load_force_feedback() || ff.FFIsForceFeedback(service) != FF_OK) return;
    if ((hr = ff.FFCreateDevice(service, &impl->ff_device)) != FF_OK)
    {
        WARN("FFCreateDevice failed, hr %#x\n", (int)hr);
        impl->ff_device = NULL;
        return;
    }
    memset(&caps, 0, sizeof(caps));
    if ((hr = ff.FFDeviceGetForceFeedbackCapabilities(impl->ff_device, &caps)) != FF_OK)
        WARN("FFDeviceGetForceFeedbackCapabilities failed, hr %#x\n", (int)hr);
    if ((caps.supportedEffects & FFCAP_ET_CUSTOMFORCE) && caps.numFfAxes >= 2) impl->ff_kind = FF_KIND_CUSTOM;
    else if (caps.supportedEffects & FFCAP_ET_CONSTANTFORCE) impl->ff_kind = FF_KIND_CONSTANT;
    else if (caps.supportedEffects & FFCAP_ET_SINE) impl->ff_kind = FF_KIND_SINE;
    if (impl->ff_kind == FF_KIND_NONE)
    {
        WARN("device %p plays no force feedback effect for rumble (effects %#x)\n", impl->device, (int)caps.supportedEffects);
        ff.FFReleaseDevice(impl->ff_device);
        impl->ff_device = NULL;
        return;
    }
    ff.FFDeviceSendForceFeedbackCommand(impl->ff_device, FFSFFC_SETACTUATORSON);
    TRACE("device %p rumbles with %s effects (%u axes)\n", impl->device,
          impl->ff_kind == FF_KIND_CUSTOM ? "custom" : impl->ff_kind == FF_KIND_CONSTANT ? "constant" : "sine",
          (int)caps.numFfAxes);
}

/* Plays the pad's motors at "low" and "high" (0 to 0xffff) until they change. */
static NTSTATUS iohid_rumble(struct iohid_device *impl, UINT low, UINT high)
{
    /* the force feedback interface's own types (UInt32 is unsigned long in a 32-bit build) */
    UInt32 axes[2] = {FFJOFS_X, FFJOFS_Y};
    SInt32 direction[2] = {1, 0}, levels[2];
    FFCUSTOMFORCE custom;
    FFCONSTANTFORCE constant;
    FFPERIODIC periodic;
    FFEFFECT effect;
    CFUUIDRef type;
    HRESULT hr;

    if (!impl->ff_device) return STATUS_NOT_SUPPORTED;
    if (!low && !high)
    {
        if (impl->ff_effect) ff.FFEffectStop(impl->ff_effect);
        return STATUS_SUCCESS;
    }
    levels[0] = (SInt32)((low * 10000ull + 32767) / 65535);
    levels[1] = (SInt32)((high * 10000ull + 32767) / 65535);

    memset(&effect, 0, sizeof(effect));
    effect.dwSize = sizeof(effect);
    effect.dwFlags = FFEFF_CARTESIAN | FFEFF_OBJECTOFFSETS;
    effect.dwDuration = FF_INFINITE;
    effect.dwGain = FF_FFNOMINALMAX;
    effect.dwTriggerButton = FFEB_NOTRIGGER;
    effect.cAxes = impl->ff_kind == FF_KIND_CUSTOM ? 2 : 1;
    effect.rgdwAxes = axes;
    effect.rglDirection = direction;
    switch (impl->ff_kind)
    {
    case FF_KIND_CUSTOM:
        custom.cChannels = 2;
        custom.dwSamplePeriod = 10000; /* microseconds */
        custom.cSamples = 2;
        custom.rglForceData = levels;
        effect.cbTypeSpecificParams = sizeof(custom);
        effect.lpvTypeSpecificParams = &custom;
        type = kFFEffectType_CustomForce_ID;
        break;
    case FF_KIND_CONSTANT:
        constant.lMagnitude = max(levels[0], levels[1]);
        effect.cbTypeSpecificParams = sizeof(constant);
        effect.lpvTypeSpecificParams = &constant;
        type = kFFEffectType_ConstantForce_ID;
        break;
    default:
        periodic.dwMagnitude = max(levels[0], levels[1]);
        periodic.lOffset = 0;
        periodic.dwPhase = 0;
        periodic.dwPeriod = 20000; /* microseconds */
        effect.cbTypeSpecificParams = sizeof(periodic);
        effect.lpvTypeSpecificParams = &periodic;
        type = kFFEffectType_Sine_ID;
        break;
    }

    if (!impl->ff_effect)
    {
        if ((hr = ff.FFDeviceCreateEffect(impl->ff_device, type, &effect, &impl->ff_effect)) != FF_OK)
        {
            WARN("FFDeviceCreateEffect failed, hr %#x\n", (int)hr);
            impl->ff_effect = NULL;
            return STATUS_UNSUCCESSFUL;
        }
        hr = ff.FFEffectStart(impl->ff_effect, 1, 0);
    }
    else hr = ff.FFEffectSetParameters(impl->ff_effect, &effect, FFEP_TYPESPECIFICPARAMS | FFEP_START);
    if (hr != FF_OK)
    {
        WARN("starting the rumble effect failed, hr %#x\n", (int)hr);
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

static void handle_IOHIDDeviceIOHIDReportCallback(void *context,
        IOReturn result, void *sender, IOHIDReportType type,
        uint32_t reportID, uint8_t *report, CFIndex report_length)
{
    struct unix_device *iface = (struct unix_device *)context;
    struct iohid_device *impl = impl_from_unix_device(iface);

    if (impl->report_id_added && impl->id_buffer) /* WINESKIN: see iohid_rumble() */
    {
        impl->id_buffer[0] = 1;
        memcpy(impl->id_buffer + 1, report, report_length);
        report = impl->id_buffer;
        ++report_length;
    }
    bus_event_queue_input_report(&event_queue, iface, report, report_length);
}

static void iohid_device_destroy(struct unix_device *iface)
{
    struct iohid_device *impl = impl_from_unix_device(iface); /* WINESKIN: see iohid_rumble() */

    if (impl->ff_effect) ff.FFDeviceReleaseEffect(impl->ff_device, impl->ff_effect);
    if (impl->ff_device) ff.FFReleaseDevice(impl->ff_device);
    impl->ff_effect = NULL;
    impl->ff_device = NULL;
    free(impl->id_buffer);
    CFRelease(impl->device); /* WINESKIN */
}

static NTSTATUS iohid_device_start(struct unix_device *iface)
{
    DWORD length;
    struct iohid_device *impl = impl_from_unix_device(iface);
    CFNumberRef num;

    num = IOHIDDeviceGetProperty(impl->device, CFSTR(kIOHIDMaxInputReportSizeKey));
    length = CFNumberToDWORD(num);
    impl->buffer = malloc(length);
    impl->id_buffer = malloc(length + 1); /* WINESKIN: see iohid_rumble() */

    IOHIDDeviceRegisterInputReportCallback(impl->device, impl->buffer, length, handle_IOHIDDeviceIOHIDReportCallback, iface);
    return STATUS_SUCCESS;
}

static void iohid_device_stop(struct unix_device *iface)
{
    struct iohid_device *impl = impl_from_unix_device(iface);

    /* WINESKIN: a removed device's callback is unregistered already, and the HID manager no longer has it */
    if (!impl->removed) IOHIDDeviceRegisterInputReportCallback(impl->device, NULL, 0, NULL, NULL);

    pthread_mutex_lock(&iohid_cs);
    list_remove(&impl->unix_device.entry);
    pthread_mutex_unlock(&iohid_cs);
}

#include "psh_hid_macros.h"

#pragma pack(push,1)
struct iohid_haptics_feature
{
    WORD waveform;
    WORD duration;
    UINT cutoff_time_ms;
};
struct iohid_haptics_features
{
    struct iohid_haptics_feature rumble;
    struct iohid_haptics_feature buzz;
};
struct iohid_haptics_intensity
{
    UINT16 rumble_intensity;
    UINT16 buzz_intensity;
};
#pragma pack(pop)

/* WINESKIN: the device's report descriptor with the haptics collections of iohid_rumble() added at the end of its
 * first application collection (rumble, then buzz, as hid_device_add_haptics() describes them), in "buffer" if
 * it holds "length" bytes; its length, or 0 when the descriptor can't take them. Sets haptics_report and
 * report_id_added. */
static UINT iohid_haptics_descriptor(struct iohid_device *impl, const BYTE *src, UINT src_len, BYTE *buffer, UINT length)
{
    UINT i = 0, size, depth = 0, top_level = 0, app_start = 0, app_end = 0, max_id = 0, out_len, pos;
    BYTE id;

    while (i < src_len)
    {
        BYTE prefix = src[i];
        UINT data = 0, j;

        if (prefix == 0xfe) /* long item */
        {
            if (i + 2 >= src_len) return 0;
            i += 3 + src[i + 1];
            continue;
        }
        size = (prefix & 3) == 3 ? 4 : prefix & 3;
        if (i + 1 + size > src_len) return 0;
        for (j = 0; j < size; j++) data |= src[i + 1 + j] << (8 * j);
        switch (prefix & 0xfc)
        {
        case 0xa0: /* Collection */
            if (!depth++)
            {
                ++top_level;
                if (!app_start && data == 1 /* Application */) app_start = i + 1 + size;
            }
            break;
        case 0xc0: /* End Collection */
            if (!depth) return 0;
            if (!--depth && app_start && !app_end) app_end = i;
            break;
        case 0x84: /* Report ID */
            max_id = max(max_id, data);
            break;
        }
        i += 1 + size;
    }
    if (!app_start || !app_end || depth || max_id >= 255 || (!max_id && top_level > 1)) return 0;

    impl->report_id_added = !max_id;
    impl->haptics_report = id = impl->report_id_added ? 2 : max_id + 1;
    {
        const BYTE haptics[] =
        {
            LOGICAL_MINIMUM(1, 0),
            LOGICAL_MAXIMUM(4, 0x0000ffff),
            PHYSICAL_MINIMUM(1, 0),
            PHYSICAL_MAXIMUM(1, 0),
            UNIT(1, 0),
            UNIT_EXPONENT(1, 0),
#define HAPTICS_COLLECTION \
            USAGE_PAGE(2, HID_USAGE_PAGE_HAPTICS), \
            USAGE(1, HID_USAGE_HAPTICS_SIMPLE_CONTROLLER), \
            COLLECTION(1, Logical), \
                REPORT_ID(1, id), \
                USAGE(1, HID_USAGE_HAPTICS_WAVEFORM_LIST), \
                COLLECTION(1, NamedArray), \
                    USAGE(4, (HID_USAGE_PAGE_ORDINAL<<16)|3), \
                    REPORT_SIZE(1, 16), \
                    REPORT_COUNT(1, 1), \
                    FEATURE(1, Data|Var|Abs|Null), \
                END_COLLECTION, \
                USAGE(1, HID_USAGE_HAPTICS_DURATION_LIST), \
                COLLECTION(1, NamedArray), \
                    USAGE(4, (HID_USAGE_PAGE_ORDINAL<<16)|3), \
                    REPORT_SIZE(1, 16), \
                    REPORT_COUNT(1, 1), \
                    FEATURE(1, Data|Var|Abs|Null), \
                END_COLLECTION, \
                USAGE(1, HID_USAGE_HAPTICS_WAVEFORM_CUTOFF_TIME), \
                UNIT(2, 0x1001), \
                UNIT_EXPONENT(1, -3), \
                LOGICAL_MINIMUM(4, 0x00000000), \
                LOGICAL_MAXIMUM(4, 0x7fffffff), \
                REPORT_SIZE(1, 32), \
                REPORT_COUNT(1, 1), \
                FEATURE(1, Data|Var|Abs), \
                UNIT(1, 0), \
                UNIT_EXPONENT(1, 0), \
                USAGE(1, HID_USAGE_HAPTICS_INTENSITY), \
                LOGICAL_MINIMUM(4, 0x00000000), \
                LOGICAL_MAXIMUM(4, 0x0000ffff), \
                REPORT_SIZE(1, 16), \
                REPORT_COUNT(1, 1), \
                OUTPUT(1, Data|Var|Abs), \
            END_COLLECTION
            HAPTICS_COLLECTION,
            HAPTICS_COLLECTION,
#undef HAPTICS_COLLECTION
        };
        const BYTE report_id_1[] = {REPORT_ID(1, 1)};

        out_len = src_len + sizeof(haptics) + (impl->report_id_added ? sizeof(report_id_1) : 0);
        if (length < out_len) return out_len;
        pos = 0;
        memcpy(buffer, src, app_start);
        pos = app_start;
        if (impl->report_id_added)
        {
            memcpy(buffer + pos, report_id_1, sizeof(report_id_1));
            pos += sizeof(report_id_1);
        }
        memcpy(buffer + pos, src + app_start, app_end - app_start);
        pos += app_end - app_start;
        memcpy(buffer + pos, haptics, sizeof(haptics));
        pos += sizeof(haptics);
        memcpy(buffer + pos, src + app_end, src_len - app_end);
        return out_len;
    }
}

#include "pop_hid_macros.h"

static NTSTATUS iohid_device_get_report_descriptor(struct unix_device *iface, BYTE *buffer,
                                                   UINT length, UINT *out_length)
{
    struct iohid_device *impl = impl_from_unix_device(iface);
    CFDataRef data = IOHIDDeviceGetProperty(impl->device, CFSTR(kIOHIDReportDescriptorKey));
    int data_length = CFDataGetLength(data);
    const UInt8 *ptr;

    ptr = CFDataGetBytePtr(data);
    /* WINESKIN: see iohid_rumble() */
    if (impl->ff_device && (*out_length = iohid_haptics_descriptor(impl, ptr, data_length, buffer, length)))
        return length < *out_length ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;

    *out_length = data_length;
    if (length < data_length)
        return STATUS_BUFFER_TOO_SMALL;

    memcpy(buffer, ptr, data_length);
    return STATUS_SUCCESS;
}

static void iohid_device_set_output_report(struct unix_device *iface, HID_XFER_PACKET *packet, IO_STATUS_BLOCK *io)
{
    IOReturn result;
    struct iohid_device *impl = impl_from_unix_device(iface);

    /* WINESKIN: see iohid_rumble() */
    if (impl->haptics_report && packet->reportId == impl->haptics_report)
    {
        struct iohid_haptics_intensity intensity;

        if (packet->reportBufferLen < sizeof(intensity) + 1)
        {
            io->Information = 0;
            io->Status = STATUS_INVALID_PARAMETER;
            return;
        }
        memcpy(&intensity, packet->reportBuffer + 1, sizeof(intensity));
        io->Status = iohid_rumble(impl, intensity.rumble_intensity, intensity.buzz_intensity);
        io->Information = io->Status ? 0 : sizeof(intensity) + 1;
        return;
    }
    if (impl->report_id_added)
        result = IOHIDDeviceSetReport(impl->device, kIOHIDReportTypeOutput, 0,
                                      packet->reportBuffer + 1, packet->reportBufferLen - 1);
    else
    result = IOHIDDeviceSetReport(impl->device, kIOHIDReportTypeOutput, packet->reportId,
                                  packet->reportBuffer, packet->reportBufferLen);
    if (result == kIOReturnSuccess)
    {
        io->Information = packet->reportBufferLen;
        io->Status = STATUS_SUCCESS;
    }
    else
    {
        io->Information = 0;
        io->Status = STATUS_UNSUCCESSFUL;
    }
}

static void iohid_device_get_feature_report(struct unix_device *iface, HID_XFER_PACKET *packet, IO_STATUS_BLOCK *io)
{
    IOReturn ret;
    CFIndex report_length = packet->reportBufferLen;
    struct iohid_device *impl = impl_from_unix_device(iface);

    /* WINESKIN: see iohid_rumble() */
    if (impl->haptics_report && packet->reportId == impl->haptics_report)
    {
        struct iohid_haptics_features features =
        {
            .rumble = {.waveform = HID_USAGE_HAPTICS_WAVEFORM_RUMBLE},
            .buzz = {.waveform = HID_USAGE_HAPTICS_WAVEFORM_BUZZ},
        };

        if (packet->reportBufferLen < sizeof(features) + 1)
        {
            io->Information = 0;
            io->Status = STATUS_BUFFER_TOO_SMALL;
            return;
        }
        packet->reportBuffer[0] = impl->haptics_report;
        memcpy(packet->reportBuffer + 1, &features, sizeof(features));
        io->Information = sizeof(features) + 1;
        io->Status = STATUS_SUCCESS;
        return;
    }
    if (impl->report_id_added)
    {
        report_length = packet->reportBufferLen - 1;
        ret = IOHIDDeviceGetReport(impl->device, kIOHIDReportTypeFeature, 0, packet->reportBuffer + 1, &report_length);
        packet->reportBuffer[0] = 1;
        ++report_length;
    }
    else
    ret = IOHIDDeviceGetReport(impl->device, kIOHIDReportTypeFeature, packet->reportId,
                               packet->reportBuffer, &report_length);
    if (ret == kIOReturnSuccess)
    {
        io->Information = report_length;
        io->Status = STATUS_SUCCESS;
    }
    else
    {
        io->Information = 0;
        io->Status = STATUS_UNSUCCESSFUL;
    }
}

static void iohid_device_set_feature_report(struct unix_device *iface, HID_XFER_PACKET *packet, IO_STATUS_BLOCK *io)
{
    IOReturn result;
    struct iohid_device *impl = impl_from_unix_device(iface);

    /* WINESKIN: see iohid_rumble(); the waveforms and their times are fixed */
    if (impl->haptics_report && packet->reportId == impl->haptics_report)
    {
        io->Information = packet->reportBufferLen;
        io->Status = STATUS_SUCCESS;
        return;
    }
    if (impl->report_id_added)
        result = IOHIDDeviceSetReport(impl->device, kIOHIDReportTypeFeature, 0,
                                      packet->reportBuffer + 1, packet->reportBufferLen - 1);
    else
    result = IOHIDDeviceSetReport(impl->device, kIOHIDReportTypeFeature, packet->reportId,
                                  packet->reportBuffer, packet->reportBufferLen);
    if (result == kIOReturnSuccess)
    {
        io->Information = packet->reportBufferLen;
        io->Status = STATUS_SUCCESS;
    }
    else
    {
        io->Information = 0;
        io->Status = STATUS_UNSUCCESSFUL;
    }
}

static const struct raw_device_vtbl iohid_device_vtbl =
{
    iohid_device_destroy,
    iohid_device_start,
    iohid_device_stop,
    iohid_device_get_report_descriptor,
    iohid_device_set_output_report,
    iohid_device_get_feature_report,
    iohid_device_set_feature_report,
};

static io_service_t get_parent_class_object(io_service_t dev, const io_name_t class_name)
{
    io_service_t tmp = dev, tmp2 = 0;

    while (!IORegistryEntryGetParentEntry(tmp, kIOServicePlane, &tmp2))
    {
        if (tmp != dev) IOObjectRelease(tmp);
        tmp = tmp2;
        if (IOObjectConformsTo(tmp, class_name)) return tmp;
    }
    if (tmp && tmp != dev) IOObjectRelease(tmp);
    return 0;
}

static BOOL get_ioregistry_number_value(io_service_t dev, CFStringRef property, UINT *val)
{
    CFDataRef data;
    BOOL ret;

    *val = 0;
    if (!(data = IORegistryEntryCreateCFProperty(dev, property, kCFAllocatorDefault, 0)))
    {
        WARN("Failed to get property %s.\n", debugstr_cf(property));
        return FALSE;
    }

    if ((ret = (CFGetTypeID(data) == CFNumberGetTypeID())))
        *val = CFNumberToDWORD((CFNumberRef)data);
    if (!ret) ERR("Got wrong data type %lu for property %s.\n", CFGetTypeID(data), debugstr_cf(property));
    CFRelease(data);
    return ret;
}

static UINT get_usb_device_number_of_interfaces(io_service_t usb_host_iface)
{
    io_service_t parent, child = 0;
    io_iterator_t iterator = 0;
    UINT iface_count = 0;

    if (IORegistryEntryGetParentEntry(usb_host_iface, kIOServicePlane, &parent))
    {
        ERR("Failed to get parent.\n");
        return -1;
    }

    if (IORegistryEntryGetChildIterator(parent, kIOServicePlane, &iterator))
    {
        ERR("Failed to get child iterator.\n");
        IOObjectRelease(parent);
        return -1;
    }

    while ((child = IOIteratorNext(iterator)))
    {
        if (IOObjectConformsTo(child, kIOUSBHostInterfaceClassName)
                || IOObjectConformsTo(child, kIOUSBInterfaceClassName))
            iface_count++;
        IOObjectRelease(child);
    }

    IOObjectRelease(parent);
    IOObjectRelease(iterator);
    return (iface_count != 0) ? iface_count : -1;
}

static void get_usb_device_info(io_service_t usb_hid_dev, struct device_desc *desc)
{
    UINT class = 0, subclass = 0, protocol = 0, num_ifaces = 0, iface_num = -1;
    io_service_t usb_host_iface = 0;
    BOOL ret = FALSE;

    if (!(usb_host_iface = get_parent_class_object(usb_hid_dev, kIOUSBHostInterfaceClassName))
            && !(usb_host_iface = get_parent_class_object(usb_hid_dev, kIOUSBInterfaceClassName)))
    {
        ERR("Failed to get IOUSBHostInterface class object.\n");
        goto exit;
    }

    if (!(ret = get_ioregistry_number_value(usb_host_iface, CFSTR(kUSBHostMatchingPropertyInterfaceClass), &class))) goto exit;
    if (!(ret = get_ioregistry_number_value(usb_host_iface, CFSTR(kUSBHostMatchingPropertyInterfaceSubClass), &subclass))) goto exit;
    if (!(ret = get_ioregistry_number_value(usb_host_iface, CFSTR(kUSBHostMatchingPropertyInterfaceProtocol), &protocol))) goto exit;
    if ((num_ifaces = get_usb_device_number_of_interfaces(usb_host_iface)) == 1) iface_num = -1;
    else if (!(ret = get_ioregistry_number_value(usb_host_iface, CFSTR(kUSBHostMatchingPropertyInterfaceNumber), &iface_num))) goto exit;

    desc->bus_id = ((class & 0xff) << 16) | ((subclass & 0xff) << 8) | (protocol & 0xff);
    desc->interface = iface_num;
exit:
    if (usb_host_iface) IOObjectRelease(usb_host_iface);
    if (!ret) desc->bus_type = BUS_TYPE_UNKNOWN;
}

static void handle_DeviceMatchingCallback(void *context, IOReturn result, void *sender, IOHIDDeviceRef IOHIDDevice)
{
    struct device_desc desc =
    {
        .interface = -1, .bus_id = -1, .is_hidraw = TRUE,
        .parent = { '/','b','u','s','/','i','o','h','i','d',0 },
    };
    struct iohid_device *impl;
    USAGE_AND_PAGE usages;
    CFStringRef str;

    usages.UsagePage = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDPrimaryUsagePageKey)));
    usages.Usage = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDPrimaryUsageKey)));

    desc.vid = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDVendorIDKey)));
    desc.pid = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDProductIDKey)));
    desc.version = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDVersionNumberKey)));
    desc.index = CFNumberToDWORD(IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDLocationIDKey)));

    if ((str = IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDTransportKey))))
    {
        if (!CFStringCompare(str, CFSTR(kIOHIDTransportBluetoothValue), 0) ||
                            !CFStringCompare(str, CFSTR(kIOHIDTransportBluetoothLowEnergyValue), 0))
            desc.bus_type = BUS_TYPE_BLUETOOTH;
        else if (!CFStringCompare(str, CFSTR(kIOHIDTransportUSBValue), 0))
            desc.bus_type = BUS_TYPE_USB;
    }

    if (usages.UsagePage != HID_USAGE_PAGE_GENERIC ||
        !(usages.Usage == HID_USAGE_GENERIC_JOYSTICK || usages.Usage == HID_USAGE_GENERIC_GAMEPAD))
    {
        /* winebus isn't currently meant to handle anything but these, and
         * opening keyboards, mice, or the Touch Bar on older MacBooks triggers
         * a permissions dialog for input monitoring.
         */
        WARN("Ignoring HID device %p (vid %04x, pid %04x): not a joystick or gamepad\n", IOHIDDevice, desc.vid, desc.pid);
        return;
    }

    if (desc.bus_type == BUS_TYPE_USB) get_usb_device_info(IOHIDDeviceGetService(IOHIDDevice), &desc);

    if (IOHIDDeviceOpen(IOHIDDevice, 0) != kIOReturnSuccess)
    {
        ERR("Failed to open HID device %p (vid %04x, pid %04x)\n", IOHIDDevice, desc.vid, desc.pid);
        return;
    }
    IOHIDDeviceScheduleWithRunLoop(IOHIDDevice, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

    str = IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDManufacturerKey));
    if (str) CFStringToWSTR(str, desc.manufacturer, ARRAY_SIZE(desc.manufacturer));
    str = IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDProductKey));
    if (str) CFStringToWSTR(str, desc.product, ARRAY_SIZE(desc.product));
    str = IOHIDDeviceGetProperty(IOHIDDevice, CFSTR(kIOHIDSerialNumberKey));
    if (str) CFStringToWSTR(str, desc.serialnumber, ARRAY_SIZE(desc.serialnumber));

    if (IOHIDDeviceConformsTo(IOHIDDevice, kHIDPage_GenericDesktop, kHIDUsage_GD_GamePad) ||
       IOHIDDeviceConformsTo(IOHIDDevice, kHIDPage_GenericDesktop, kHIDUsage_GD_Joystick))
    {
        /* WINESKIN: a DualShock 4 or DualSense is an XInput gamepad too (winexinput maps its layout):
           macOS has no Xbox controller driver, and controllers with an XInput mode on Windows
           (8BitDo's) present themselves as a DualShock 4 on the Mac */
        // if (is_xbox_gamepad(desc.vid, desc.pid))
        if (is_xbox_gamepad(desc.vid, desc.pid) || is_dualshock4_gamepad(desc.vid, desc.pid) ||
            is_dualsense_gamepad(desc.vid, desc.pid) || desc.vid == 0x2dc8 /* 8BitDo, D-input mode */)
            desc.is_gamepad = TRUE;
    }

    TRACE("dev %p, desc %s.\n", IOHIDDevice, debugstr_device_desc(&desc));

    if (!(impl = raw_device_create(&iohid_device_vtbl, sizeof(struct iohid_device)))) return;
    list_add_tail(&device_list, &impl->unix_device.entry);
    impl->device = (IOHIDDeviceRef)CFRetain(IOHIDDevice); /* WINESKIN: the HID manager releases its own on removal */
    impl->buffer = NULL;
    iohid_open_force_feedback(impl); /* WINESKIN: see iohid_rumble() */

    bus_event_queue_device_created(&event_queue, &impl->unix_device, &desc);
}

static void handle_RemovalCallback(void *context, IOReturn result, void *sender, IOHIDDeviceRef IOHIDDevice)
{
    struct iohid_device *impl;

    TRACE("OS/X IOHID Device Removed %p\n", IOHIDDevice);
    IOHIDDeviceRegisterInputReportCallback(IOHIDDevice, NULL, 0, NULL, NULL);
    /* Note: Yes, we leak the buffer. But according to research there is no
             safe way to deallocate that buffer. */
    IOHIDDeviceUnscheduleFromRunLoop(IOHIDDevice, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(IOHIDDevice, 0);

    impl = find_device_from_iohid(IOHIDDevice);
    if (impl) impl->removed = TRUE; /* WINESKIN */
    if (impl) bus_event_queue_device_removed(&event_queue, &impl->unix_device);
    else WARN("failed to find device for iohid device %p\n", IOHIDDevice);
}

NTSTATUS iohid_bus_init(void *args)
{
    TRACE("args %p\n", args);

    options = args;

    if (!(hid_manager = IOHIDManagerCreate(kCFAllocatorDefault, 0L)))
    {
        ERR("IOHID manager creation failed\n");
        return STATUS_UNSUCCESSFUL;
    }

    run_loop = CFRunLoopGetCurrent();

    IOHIDManagerSetDeviceMatching(hid_manager, NULL);
    IOHIDManagerRegisterDeviceMatchingCallback(hid_manager, handle_DeviceMatchingCallback, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(hid_manager, handle_RemovalCallback, NULL);
    IOHIDManagerScheduleWithRunLoop(hid_manager, run_loop, kCFRunLoopDefaultMode);
    return STATUS_SUCCESS;
}

NTSTATUS iohid_bus_wait(void *args)
{
    struct bus_event *result = args;
    CFRunLoopRunResult ret;

    /* cleanup previously returned event */
    bus_event_cleanup(result);

    do
    {
        if (bus_event_queue_pop(&event_queue, result)) return STATUS_PENDING;
        pthread_mutex_lock(&iohid_cs);
        ret = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 10, TRUE);
        pthread_mutex_unlock(&iohid_cs);
    } while (ret != kCFRunLoopRunStopped);

    TRACE("IOHID main loop exiting\n");
    bus_event_queue_destroy(&event_queue);
    IOHIDManagerRegisterDeviceMatchingCallback(hid_manager, NULL, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(hid_manager, NULL, NULL);
    CFRelease(hid_manager);
    return STATUS_SUCCESS;
}

NTSTATUS iohid_bus_stop(void *args)
{
    if (!run_loop) return STATUS_SUCCESS;

    IOHIDManagerUnscheduleFromRunLoop(hid_manager, run_loop, kCFRunLoopDefaultMode);
    CFRunLoopStop(run_loop);
    return STATUS_SUCCESS;
}

#else

NTSTATUS iohid_bus_init(void *args)
{
    WARN("IOHID support not compiled in!\n");
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS iohid_bus_wait(void *args)
{
    WARN("IOHID support not compiled in!\n");
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS iohid_bus_stop(void *args)
{
    WARN("IOHID support not compiled in!\n");
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* __APPLE__ */
