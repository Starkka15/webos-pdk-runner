/*
 * pdl_stub.c — PDL (Palm Development Library) API implementation
 * Emulates the webOS PDL API for the HP TouchPad.
 * Built as an ARM shared library, loaded by games via QEMU user-mode.
 *
 * API reference: /opt/PalmPDK/include/PDL.h, PDL_types.h, PDL_Services.h,
 *                PDL_JS.h, PDL_deprecated.h, PDL_Sensors.h, PDL_Purchase.h
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ---- PDL type definitions (matching PDL_types.h) ---- */

typedef int PDL_bool;
#define PDL_TRUE  1
#define PDL_FALSE 0

typedef enum {
    PDL_NOERROR = 0,
    PDL_EMEMORY,
    PDL_ECONNECTION,
    PDL_INVALIDINPUT,
    PDL_EOTHER,
    PDL_UNINIT,
    PDL_NOTALLOWED,
    PDL_LICENSEFAILURE,
    PDL_STRINGTOOSMALL,
    PDL_SYSTEMERROR_FILE,
    PDL_SYSTEMERROR_NET,
    PDL_APPINFO,
    PDL_ESTATE
} PDL_Err;

typedef enum {
    PDL_ORIENTATION_0 = 0,
    PDL_ORIENTATION_90,
    PDL_ORIENTATION_180,
    PDL_ORIENTATION_270
} PDL_Orientation;

typedef enum {
    PDL_AGGRESSION_LESSTOUCHES = 0,
    PDL_AGGRESSION_MORETOUCHES
} PDL_TouchAggression;

typedef enum {
    PDL_OGL_1_1 = 0,
    PDL_OGL_2_0
} PDL_OGLVersion;

typedef struct {
    double latitude;
    double longitude;
    double altitude;
    double horizontalAccuracy;
    double verticalAccuracy;
    double heading;
    double velocity;
} PDL_Location;

typedef struct {
    int confidence;
    double magneticBearing;
    double trueBearing;
} PDL_Compass;

typedef struct {
    int horizontalPixels;
    int verticalPixels;
    int horizontalDPI;
    int verticalDPI;
    double aspectRatio;
} PDL_ScreenMetrics;

#define PDL_VERSION_STR_SIZE 256
typedef struct {
    int majorVersion;
    int minorVersion;
    int revision;
    char versionStr[PDL_VERSION_STR_SIZE];
} PDL_OSVersion;

typedef struct {
    unsigned int ipaddress;
    unsigned int netmask;
    unsigned int broadcast;
} PDL_NetInfo;

/* Hardware IDs (from PDL_types.h) */
#define HARDWARE_UNKNOWN    -1
#define HARDWARE_PRE        101
#define HARDWARE_PRE_PLUS   102
#define HARDWARE_PIXI       201
#define HARDWARE_VEER       301
#define HARDWARE_PRE_2      401
#define HARDWARE_PRE_3      501
#define HARDWARE_TOUCHPAD   601

/* Opaque types */
typedef void PDL_ServiceParameters;
typedef void PDL_JSParameters;
typedef PDL_bool (*PDL_ServiceCallbackFunc)(PDL_ServiceParameters *params, void *user);
typedef PDL_bool (*PDL_JSHandlerFunc)(PDL_JSParameters *params);

/* ---- Helper to safely fill a buffer ---- */
static PDL_Err fill_buffer(char *buffer, int bufferLen, const char *value) {
    if (!buffer || bufferLen <= 0) return PDL_INVALIDINPUT;
    int len = strlen(value);
    if (len >= bufferLen) {
        memcpy(buffer, value, bufferLen - 1);
        buffer[bufferLen - 1] = '\0';
        return PDL_STRINGTOOSMALL;
    }
    memcpy(buffer, value, len + 1);
    return PDL_NOERROR;
}

/* ==================================================================
 *  PDL.h — Core API
 * ================================================================== */

PDL_Err PDL_Init(unsigned int flags) {
    (void)flags;
    fprintf(stderr, "[PDL] PDL_Init(flags=0x%x)\n", flags);
    return PDL_NOERROR;
}

void PDL_Quit(void) {
    fprintf(stderr, "[PDL] PDL_Quit()\n");
}

PDL_Err PDL_LaunchEmail(const char *Subject, const char *Body) {
    (void)Subject; (void)Body;
    fprintf(stderr, "[PDL] PDL_LaunchEmail()\n");
    return PDL_NOERROR;
}

PDL_Err PDL_LaunchEmailTo(const char *Subject, const char *Body,
                           int numRecipients, const char **recipients) {
    (void)Subject; (void)Body; (void)numRecipients; (void)recipients;
    return PDL_NOERROR;
}

PDL_Err PDL_LaunchBrowser(const char *Url) {
    (void)Url;
    fprintf(stderr, "[PDL] PDL_LaunchBrowser(%s)\n", Url ? Url : "null");
    return PDL_NOERROR;
}

const char *PDL_GetKeyName(int Key) {
    (void)Key;
    return "Unknown";
}

PDL_Err PDL_GetLanguage(char *buffer, int bufferLen) {
    return fill_buffer(buffer, bufferLen, "en");
}

PDL_Err PDL_GetRegionCountryName(char *buffer, int bufferLen) {
    return fill_buffer(buffer, bufferLen, "United States");
}

PDL_Err PDL_GetRegionCountryCode(char *buffer, int bufferLen) {
    return fill_buffer(buffer, bufferLen, "us");
}

PDL_Err PDL_GetNetInfo(const char *interfaceName, PDL_NetInfo *interfaceInfo) {
    (void)interfaceName;
    if (interfaceInfo) memset(interfaceInfo, 0, sizeof(*interfaceInfo));
    return PDL_NOERROR;
}

PDL_Err PDL_SetOrientation(PDL_Orientation orientation) {
    (void)orientation;
    return PDL_NOERROR;
}

PDL_Err PDL_BannerMessagesEnable(PDL_bool Enable) {
    (void)Enable;
    return PDL_NOERROR;
}

PDL_Err PDL_GesturesEnable(PDL_bool Enable) {
    (void)Enable;
    return PDL_NOERROR;
}

PDL_Err PDL_CustomPauseUiEnable(PDL_bool Enable) {
    (void)Enable;
    return PDL_NOERROR;
}

PDL_Err PDL_NotifyMusicPlaying(PDL_bool MusicPlaying) {
    (void)MusicPlaying;
    return PDL_NOERROR;
}

PDL_Err PDL_SetAutomaticSoundPausing(PDL_bool AutomaticallyPause) {
    (void)AutomaticallyPause;
    return PDL_NOERROR;
}

PDL_Err PDL_SetFirewallPortStatus(int port, PDL_bool Open) {
    (void)port; (void)Open;
    return PDL_NOERROR;
}

/* Fills the buffer with a unique device ID (real API signature) */
PDL_Err PDL_GetUniqueID(char *buffer, int bufferLen) {
    fprintf(stderr, "[PDL] PDL_GetUniqueID(buf=%p, len=%d)\n", buffer, bufferLen);
    return fill_buffer(buffer, bufferLen, "WEBOS-EMU-0000000000");
}

/* Fills the buffer with the device name (real API signature) */
PDL_Err PDL_GetDeviceName(char *buffer, int bufferLen) {
    fprintf(stderr, "[PDL] PDL_GetDeviceName(buf=%p, len=%d)\n", buffer, bufferLen);
    return fill_buffer(buffer, bufferLen, "TouchPad");
}

/* Fills the buffer with the data file path (real API signature) */
PDL_Err PDL_GetDataFilePath(const char *dataFileName, char *buffer, int bufferLen) {
    /* On real webOS, returns /media/internal/appdata/<appid>/<dataFileName>
     * For emulation, just return the filename as-is (game's CWD) */
    if (!dataFileName) return PDL_INVALIDINPUT;
    return fill_buffer(buffer, bufferLen, dataFileName);
}

/* Fills the buffer with a value from appinfo.json (real API signature) */
PDL_Err PDL_GetAppinfoValue(const char *name, char *buffer, int bufferLen) {
    if (!name || !buffer || bufferLen <= 0) return PDL_INVALIDINPUT;
    /* TODO: parse appinfo.json from CWD for the real value */
    buffer[0] = '\0';
    return PDL_NOERROR;
}

PDL_Err PDL_EnableLocationTracking(PDL_bool activate) {
    (void)activate;
    return PDL_NOERROR;
}

PDL_Err PDL_GetLocation(PDL_Location *location) {
    if (location) memset(location, 0, sizeof(*location));
    return PDL_NOERROR;
}

PDL_bool PDL_IsPlugin(void) {
    return PDL_FALSE;
}

/* Returns HARDWARE_TOUCHPAD (601) — the HP TouchPad */
int PDL_GetHardwareID(void) {
    fprintf(stderr, "[PDL] PDL_GetHardwareID() = %d\n", HARDWARE_TOUCHPAD);
    return HARDWARE_TOUCHPAD;
}

PDL_Err PDL_GetScreenMetrics(PDL_ScreenMetrics *outMetrics) {
    if (outMetrics) {
        outMetrics->horizontalPixels = 1024;
        outMetrics->verticalPixels = 768;
        outMetrics->horizontalDPI = 132;
        outMetrics->verticalDPI = 132;
        outMetrics->aspectRatio = 1.0;
    }
    return PDL_NOERROR;
}

const char *PDL_GetError(void) {
    return "";
}

PDL_Err PDL_GetOSVersion(PDL_OSVersion *osVersion) {
    if (osVersion) {
        osVersion->majorVersion = 3;
        osVersion->minorVersion = 0;
        osVersion->revision = 5;
        strncpy(osVersion->versionStr, "3.0.5", PDL_VERSION_STR_SIZE);
    }
    return PDL_NOERROR;
}

int PDL_GetPDKVersion(void) {
    fprintf(stderr, "[PDL] PDL_GetPDKVersion() = 300\n");
    return 300;
}

PDL_Err PDL_SetTouchAggression(PDL_TouchAggression aggression) {
    (void)aggression;
    return PDL_NOERROR;
}

PDL_Err PDL_Minimize(void) {
    fprintf(stderr, "[PDL] PDL_Minimize()\n");
    return PDL_NOERROR;
}

PDL_Err PDL_Vibrate(int periodMS, int durationMS) {
    (void)periodMS; (void)durationMS;
    return PDL_NOERROR;
}

PDL_Err PDL_EnableCompass(PDL_bool activate) {
    (void)activate;
    return PDL_NOERROR;
}

PDL_Err PDL_GetCompass(PDL_Compass *compass) {
    if (compass) memset(compass, 0, sizeof(*compass));
    return PDL_NOERROR;
}

PDL_Err PDL_SetKeyboardState(PDL_bool bVisible) {
    (void)bVisible;
    return PDL_NOERROR;
}

PDL_Err PDL_LoadOGL(PDL_OGLVersion version) {
    (void)version;
    return PDL_NOERROR;
}

void PDL_Log(const char *format, ...) {
    (void)format;
    /* Silently ignore — on real webOS this writes to /media/internal/tracking.txt */
}

/* ==================================================================
 *  PDL_Services.h — Luna Service Bus
 * ================================================================== */

PDL_Err PDL_ServiceCall(const char *uri, const char *payload) {
    (void)uri; (void)payload;
    fprintf(stderr, "[PDL] PDL_ServiceCall(%s, %s)\n",
            uri ? uri : "null", payload ? payload : "null");
    return PDL_NOERROR;
}

PDL_Err PDL_ServiceCallWithCallback(const char *uri, const char *payload,
                                     PDL_ServiceCallbackFunc callback,
                                     void *user, PDL_bool removeAfterResponse) {
    (void)uri; (void)payload; (void)callback; (void)user; (void)removeAfterResponse;
    return PDL_NOERROR;
}

PDL_Err PDL_UnregisterServiceCallback(PDL_ServiceCallbackFunc callback) {
    (void)callback;
    return PDL_NOERROR;
}

PDL_bool PDL_ParamExists(PDL_ServiceParameters *parms, const char *name) {
    (void)parms; (void)name;
    return PDL_FALSE;
}

void PDL_GetParamString(PDL_ServiceParameters *parms, const char *name,
                         char *buffer, int bufferLen) {
    (void)parms; (void)name;
    if (buffer && bufferLen > 0) buffer[0] = '\0';
}

int PDL_GetParamInt(PDL_ServiceParameters *parms, const char *name) {
    (void)parms; (void)name;
    return 0;
}

double PDL_GetParamDouble(PDL_ServiceParameters *parms, const char *name) {
    (void)parms; (void)name;
    return 0.0;
}

PDL_bool PDL_GetParamBool(PDL_ServiceParameters *parms, const char *name) {
    (void)parms; (void)name;
    return PDL_FALSE;
}

const char *PDL_GetParamJson(PDL_ServiceParameters *parms) {
    (void)parms;
    return "{}";
}

/* ==================================================================
 *  PDL_JS.h — JavaScript Bridge
 * ================================================================== */

PDL_Err PDL_RegisterJSHandler(const char *functionName, PDL_JSHandlerFunc function) {
    (void)functionName; (void)function;
    return PDL_NOERROR;
}

PDL_Err PDL_RegisterPollingJSHandler(const char *functionName, PDL_JSHandlerFunc function) {
    (void)functionName; (void)function;
    return PDL_NOERROR;
}

PDL_Err PDL_JSRegistrationComplete(void) {
    return PDL_NOERROR;
}

int PDL_HandleJSCalls(void) {
    return 0;
}

const char *PDL_GetJSFunctionName(PDL_JSParameters *parms) {
    (void)parms;
    return "";
}

PDL_bool PDL_IsPoller(PDL_JSParameters *parms) {
    (void)parms;
    return PDL_FALSE;
}

int PDL_GetNumJSParams(PDL_JSParameters *parms) {
    (void)parms;
    return 0;
}

const char *PDL_GetJSParamString(PDL_JSParameters *parms, int paramNum) {
    (void)parms; (void)paramNum;
    return "";
}

int PDL_GetJSParamInt(PDL_JSParameters *parms, int paramNum) {
    (void)parms; (void)paramNum;
    return 0;
}

double PDL_GetJSParamDouble(PDL_JSParameters *parms, int paramNum) {
    (void)parms; (void)paramNum;
    return 0.0;
}

PDL_Err PDL_JSReply(PDL_JSParameters *parms, const char *reply) {
    (void)parms; (void)reply;
    return PDL_NOERROR;
}

PDL_Err PDL_JSException(PDL_JSParameters *parms, const char *reply) {
    (void)parms; (void)reply;
    return PDL_NOERROR;
}

PDL_Err PDL_CallJS(const char *functionName, const char **params, int numParams) {
    (void)functionName; (void)params; (void)numParams;
    return PDL_NOERROR;
}

void *PDL_SetFullscreen(int width, int height, int bpp, unsigned int flags) {
    (void)width; (void)height; (void)bpp; (void)flags;
    return NULL;
}

PDL_Err PDL_DismissFullscreen(void) {
    return PDL_NOERROR;
}

PDL_bool PDL_IsFullscreenPlugin(void) {
    return PDL_FALSE;
}

/* ==================================================================
 *  PDL_deprecated.h
 * ================================================================== */

PDL_Err PDLNet_Get_Info(const char *_interface, PDL_NetInfo *interfaceInfo) {
    return PDL_GetNetInfo(_interface, interfaceInfo);
}

PDL_Err PDL_CheckLicense(void) {
    return PDL_NOERROR;
}

PDL_Err PDL_ScreenTimeoutEnable(PDL_bool Enable) {
    (void)Enable;
    return PDL_NOERROR;
}

/* Deprecated — now fills buffer with "./" */
PDL_Err PDL_GetCallingPath(char *buffer, int bufferLen) {
    return fill_buffer(buffer, bufferLen, "./");
}

const char *PDL_GetHardware(void) {
    return "touchpad";
}

/* ==================================================================
 *  PDL_Sensors.h stubs
 * ================================================================== */

/* Sensor types (Sint32 in real header) */
typedef int PDL_SensorType;
#define PDL_SENSOR_NONE            (-1)
#define PDL_SENSOR_ACCELEROMETER   0
#define PDL_SENSOR_COMPASS         1

/* Sensor event structs matching real PDL_Sensors.h layout */
typedef struct { PDL_SensorType type; float x, y, z; } PDL_AccelerometerEvent;
typedef union {
    PDL_SensorType type;
    PDL_AccelerometerEvent accelerometer;
    unsigned char reserved[128];
} PDL_SensorEvent;

/* Read accelerometer values from input SHM (written by display server from keyboard) */
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>

static int accel_enabled = 0;
static void *accel_shm = NULL;

static void ensure_accel_shm(void) {
    if (accel_shm) return;
    int fd = shm_open("/webos_pdk_input", O_RDONLY, 0);
    if (fd < 0) return;
    accel_shm = mmap(NULL, 64 * 1024, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (accel_shm == MAP_FAILED) accel_shm = NULL;
}

static void read_accel(float *x, float *y, float *z) {
    ensure_accel_shm();
    if (accel_shm) {
        /* Offsets match pdk_input.h: accel_x at byte 16, y at 20, z at 24 */
        *x = *(float *)((char *)accel_shm + 16);
        *y = *(float *)((char *)accel_shm + 20);
        *z = *(float *)((char *)accel_shm + 24);
    } else {
        *x = 0.0f; *y = 0.0f; *z = -9.8f;
    }
}

PDL_Err PDL_EnableAccelerometer(PDL_bool enable) {
    accel_enabled = enable;
    return PDL_NOERROR;
}

PDL_bool PDL_SensorExists(PDL_SensorType sensor) {
    /* Report accelerometer as available */
    if (sensor == PDL_SENSOR_ACCELEROMETER) return PDL_TRUE;
    return PDL_FALSE;
}

PDL_Err PDL_EnableSensor(PDL_SensorType sensor, PDL_bool bEnable) {
    if (sensor == PDL_SENSOR_ACCELEROMETER) accel_enabled = bEnable;
    return PDL_NOERROR;
}

PDL_Err PDL_PollSensor(PDL_SensorType sensor, PDL_SensorEvent *event) {
    if (!event) return PDL_NOERROR;
    memset(event, 0, sizeof(*event));
    if (sensor == PDL_SENSOR_ACCELEROMETER && accel_enabled) {
        event->type = PDL_SENSOR_ACCELEROMETER;
        read_accel(&event->accelerometer.x,
                   &event->accelerometer.y,
                   &event->accelerometer.z);
    } else {
        event->type = PDL_SENSOR_NONE;
    }
    return PDL_NOERROR;
}

PDL_Err PDL_PollActiveSensors(PDL_SensorEvent *event) {
    if (!event) return PDL_NOERROR;
    memset(event, 0, sizeof(*event));
    if (accel_enabled) {
        event->type = PDL_SENSOR_ACCELEROMETER;
        read_accel(&event->accelerometer.x,
                   &event->accelerometer.y,
                   &event->accelerometer.z);
    } else {
        event->type = PDL_SENSOR_NONE;
    }
    return PDL_NOERROR;
}

/* ==================================================================
 *  PDL_Purchase.h stubs — in-app purchases
 * ================================================================== */

/* Opaque purchase types (forward-declared structs in PDL_types.h) */
typedef struct PDL_ItemInfo PDL_ItemInfo;
typedef struct PDL_ItemReceipt PDL_ItemReceipt;
typedef struct PDL_ItemCollection PDL_ItemCollection;

PDL_ItemCollection *PDL_GetAvailableItems(void) {
    return NULL;
}

PDL_ItemReceipt *PDL_PurchaseItem(const char *itemID, int qty, const char *usr) {
    (void)itemID; (void)qty; (void)usr;
    return NULL;
}

PDL_ItemInfo *PDL_GetItemInfo(const char *itemID) {
    (void)itemID;
    return NULL;
}

PDL_ItemReceipt *PDL_GetPendingPurchaseInfo(const char *orderNo) {
    (void)orderNo;
    return NULL;
}

const char *PDL_GetItemJSON(PDL_ItemInfo *itemInfo) {
    (void)itemInfo;
    return "{}";
}

const char *PDL_GetItemReceiptJSON(PDL_ItemReceipt *receipt) {
    (void)receipt;
    return "{}";
}

const char *PDL_GetItemCollectionJSON(PDL_ItemCollection *itemCollectionInfo) {
    (void)itemCollectionInfo;
    return "{}";
}

void PDL_FreeItemInfo(PDL_ItemInfo *itemInfo) {
    (void)itemInfo;
}

void PDL_FreeItemReceipt(PDL_ItemReceipt *itemInfo) {
    (void)itemInfo;
}

void PDL_FreeItemCollection(PDL_ItemCollection *itemCollectionInfo) {
    (void)itemCollectionInfo;
}

/* ==================================================================
 *  Sync/context stubs (used by some games for cloud save)
 * ================================================================== */

void *PDL_NewCtx(void) {
    return NULL;
}

void PDL_FreeCtx(void *ctx) {
    (void)ctx;
}

PDL_Err PDL_RemoteSync(void *ctx, const char *url, const char *data) {
    (void)ctx; (void)url; (void)data;
    return PDL_NOERROR;
}

PDL_Err PDL_ServerConfig(void *ctx, const char *key, const char *value) {
    (void)ctx; (void)key; (void)value;
    return PDL_NOERROR;
}

PDL_Err PDL_Sync(void *ctx) {
    (void)ctx;
    return PDL_NOERROR;
}

/* ==================================================================
 *  PDL_InitConfig — webOS 3.x addition
 * ================================================================== */

PDL_Err PDL_InitConfig(const char *config) {
    (void)config;
    fprintf(stderr, "[PDL] PDL_InitConfig(%s)\n", config ? config : "null");
    return PDL_NOERROR;
}

/* ==================================================================
 *  PDL_GestureAreaEnable (non-standard, some games use it)
 * ================================================================== */

PDL_Err PDL_GestureAreaEnable(PDL_bool enable) {
    (void)enable;
    return PDL_NOERROR;
}

PDL_Err PDL_SetFirewallRules(const char *rules) {
    (void)rules;
    return PDL_NOERROR;
}

/* C++ mangled symbol present in real libpdl.so: _Z16PDL_ServicesQuitv
 * Export both the C name and C++ mangled name */
void PDL_ServicesQuit(void) {
    /* Internal cleanup — nothing to do in stub */
}
__asm__(".globl _Z16PDL_ServicesQuitv\n"
        "_Z16PDL_ServicesQuitv = PDL_ServicesQuit\n");
