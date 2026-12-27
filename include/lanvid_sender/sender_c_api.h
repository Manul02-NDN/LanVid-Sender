#pragma once
/*
 * LanVid Sender — Public C ABI (v3.1.0)
 * Multi-Camera Physical Capture & LanVid Transmitter Engine (up to 9 simultaneous cameras).
 */

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
  #if defined(LVS_BUILD_SHARED)
    #define LVS_API __declspec(dllexport)
  #elif defined(LVS_USE_SHARED)
    #define LVS_API __declspec(dllimport)
  #else
    #define LVS_API
  #endif
#elif defined(__GNUC__) || defined(__clang__)
  #define LVS_API __attribute__((visibility("default")))
#else
  #define LVS_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define LVS_VERSION_MAJOR 3
#define LVS_VERSION_MINOR 1
#define LVS_VERSION_PATCH 0

#define LVS_MAX_SLOTS        9
#define LVS_MAX_CAMERA_MODES 16

typedef enum LvsError {
    LVS_OK               =  0,
    LVS_ERR_INVALID_ARG  = -1,
    LVS_ERR_NOT_RUNNING  = -2,
    LVS_ERR_CAPTURE      = -3,
    LVS_ERR_NETWORK      = -4,
    LVS_ERR_INTERNAL     = -5
} LvsError;

typedef enum LvsProtocolMode {
    LVS_PROTO_ULLC_AUTO = 0, /* ULLC-HE v12.2 Auto-Discovery Server (5029..5037) for OBS & LanVid Monitor */
    LVS_PROTO_LVSP_PUSH = 1  /* Direct LVSP v1 UDP Push (DCT / HW H.264 / HEVC) to dest_ip:dest_port */
} LvsProtocolMode;

typedef enum LvsLvspCodec {
    LVS_CODEC_DCT  = 0,
    LVS_CODEC_H264 = 1,
    LVS_CODEC_H265 = 2
} LvsLvspCodec;

typedef enum LvsSlotRunState {
    LVS_SLOT_STOPPED      = 0,
    LVS_SLOT_STANDBY      = 1, /* Capturing preview + advertising on LAN, waiting for OBS / Monitor */
    LVS_SLOT_STREAMING    = 2, /* Actively transmitting video/audio over LanVid */
    LVS_SLOT_RECONNECTING = 3, /* Physical USB/HDMI cable disconnected; auto-reconnecting */
    LVS_SLOT_ERROR        = 4
} LvsSlotRunState;

typedef enum LvsTallyLevel {
    LVS_TALLY_STANDBY = 0,
    LVS_TALLY_PREVIEW = 1,
    LVS_TALLY_PROGRAM = 2
} LvsTallyLevel;

typedef struct LvsCameraModeInfo {
    int32_t width;
    int32_t height;
    int32_t fps;
    char    pixel_format[16]; /* "NV12", "YUY2", "MJPG", "RGB32", "SYNTH" */
} LvsCameraModeInfo;

typedef struct LvsPhysicalCameraInfo {
    char              device_id[256];     /* Stable OS symbolic link / bus path / "synthetic:smpte_bars" */
    char              friendly_name[128]; /* Human-readable camera / capture card name */
    uint8_t           is_virtual;         /* 1 if detected as virtual camera */
    uint8_t           is_synthetic;       /* 1 if built-in SMPTE Color Bars test generator */
    uint8_t           supports_optics;    /* 1 if UVC focus/exposure/zoom supported */
    uint8_t           mode_count;
    LvsCameraModeInfo modes[LVS_MAX_CAMERA_MODES];
} LvsPhysicalCameraInfo;

typedef struct LvsAudioInputInfo {
    char    device_id[256];     /* "" or "none" = disabled, "default" = OS default mic */
    char    friendly_name[128];
    int32_t channels;
    int32_t sample_rate;
    uint8_t is_default;
} LvsAudioInputInfo;

typedef struct LvsGpuDeviceInfo {
    int32_t index;
    char    name[128];
    uint8_t supports_vulkan_ullc;
} LvsGpuDeviceInfo;

typedef struct LvsSlotConfig {
    uint8_t  enabled;            /* 1 = active slot (allocated camera + LAN transmitter) */
    uint8_t  auto_start_tx;      /* 1 = start LAN advertising / TX immediately when engine starts */
    uint8_t  protocol_mode;      /* LvsProtocolMode (default LVS_PROTO_ULLC_AUTO) */
    uint8_t  lvsp_codec;         /* LvsLvspCodec when protocol_mode == LVS_PROTO_LVSP_PUSH */

    char     camera_name[64];    /* Broadcast name seen in OBS / LanVid Monitor ("Cam 1 - Main") */
    char     video_device_id[256];
    char     audio_device_id[256]; /* "" or "none" = no audio, "auto" = match video device mic */

    int32_t  width;              /* 1920, 1280, or 640 (default 1920) */
    int32_t  height;             /* 1080, 720, or 360  (default 1080) */
    int32_t  fps;                /* 60, 50, 30, 25, 24 (default 60) */

    uint32_t on_air_kbps;        /* Program ON AIR target bitrate (default 35000 kbps) */
    uint32_t preview_kbps;       /* Preview target bitrate (default 12000 kbps) */
    uint8_t  auto_tally_bitrate; /* 1 = auto switch PGM <-> PVW bitrate */

    int32_t  gpu_device_index;   /* -1 = Auto Multi-GPU Balance (GPU1/GPU0), 0..N-1 = pinned GPU */
    int32_t  rotation_deg;       /* 0, 90, 180, 270 */
    uint8_t  mirror_horizontal;  /* 0 or 1 */
    uint8_t  audio_muted;        /* 0 or 1 */
    float    audio_gain_db;      /* -24.0 .. +24.0 dB (default 0.0) */

    /* Direct LVSP Push destination (used when protocol_mode == LVS_PROTO_LVSP_PUSH) */
    char     dest_ip[64];        /* default "127.0.0.1" or discovered Monitor IP */
    uint16_t dest_port;          /* default 5006 (Multi-Cam Demux) or 5000 (Direct) */
    uint16_t preferred_lvsp_port;/* default 5029 + slot_index */

    /* ARCH-03 Pipeline Profile & Gimbal/Tripod Mode */
    uint8_t  pipeline_profile;   /* 0 = STAGE_ULL (<=20 ms), 1 = BROADCAST_HQ (<=100 ms) */
    uint8_t  gimbal_mode;        /* 0 = handheld/OIS, 1 = gimbal/tripod (no EIS crop) */
} LvsSlotConfig;

typedef struct LvsSlotStatus {
    int32_t  slot_index;         /* 0..8 */
    uint8_t  enabled;
    uint8_t  transmitting;       /* 1 = LAN transmitter started */
    int32_t  run_state;          /* LvsSlotRunState */
    uint8_t  tally_state;        /* LvsTallyLevel (0=STBY, 1=PVW, 2=PGM) */
    uint8_t  protocol_mode;
    uint8_t  gpu_active;         /* 1 = Vulkan / HW GPU encoder active */
    int32_t  assigned_gpu_index;

    uint16_t stream_id;
    uint16_t bound_lvsp_port;
    uint16_t dest_udp_port;
    char     camera_uuid[64];
    char     camera_name[64];
    char     physical_device_name[128];
    char     capture_format[16];
    char     encoder_label[64];  /* e.g. "ULLC-HE VK (GTX 1070 Ti)" or "LVSP DCT AVX2" */
    char     receiver_ip[64];

    int32_t  capture_width;
    int32_t  capture_height;
    int32_t  encode_width;
    int32_t  encode_height;
    float    capture_fps;
    float    encode_fps;
    float    bitrate_mbps;
    float    encode_ms;
    float    rtt_ms;
    float    audio_peak_dbfs;
    float    audio_rms_dbfs;

    uint64_t frames_captured;
    uint64_t frames_encoded;
    uint64_t packets_sent;
    uint64_t fec_repairs_sent;
} LvsSlotStatus;

typedef struct LvsEngineConfig {
    char     bind_nic_ip[64];       /* "" or "0.0.0.0" = Auto LAN route */
    char     secondary_nic_ip[64];  /* Optional 1+1 failover NIC IP for LVSP Push */
    uint8_t  show_virtual_cameras;  /* 0 = hide LanVid Cam 1..9 & virtual cams (Loopback Guard) */
    uint8_t  enable_local_preview;  /* 1 = generate BGRA8 preview frames for 3x3 UI */
    char     config_path[512];      /* "" = OS default config.json, "none" = ephemeral */
    LvsSlotConfig slots[LVS_MAX_SLOTS];
} LvsEngineConfig;

typedef struct LvsEngineTelemetry {
    int32_t  active_slots;
    int32_t  streaming_slots;
    int32_t  program_on_air_slots;
    float    total_bitrate_mbps;
    float    max_encode_ms;
    uint64_t total_frames_encoded;
    uint64_t total_packets_sent;
    char     local_lan_ip[64];
    char     primary_gpu_name[128];
    int32_t  gpu_count;
} LvsEngineTelemetry;

typedef struct LvsPreviewFrameView {
    const uint8_t* data;         /* BGRA8888 top-down pixels */
    int32_t        width;
    int32_t        height;
    int32_t        stride;
    uint64_t       frame_seq;
    uint64_t       timestamp_ns;
    const void*    internal_token;
} LvsPreviewFrameView;

typedef struct LvsSenderHandle LvsSenderHandle;

LVS_API int  lvs_check_abi_compatibility(int major, int minor);
LVS_API void lvs_default_slot_config(int slot_index, LvsSlotConfig* out_cfg);
LVS_API void lvs_default_engine_config(LvsEngineConfig* out_cfg);

/* Hardware enumeration (Physical Cameras, Audio Inputs, Vulkan GPUs, LAN NICs) */
LVS_API int  lvs_enumerate_physical_cameras(int include_virtual,
                                            LvsPhysicalCameraInfo* out_cams,
                                            int max_cams);
LVS_API int  lvs_enumerate_audio_inputs(LvsAudioInputInfo* out_inputs, int max_inputs);
LVS_API int  lvs_enumerate_gpus(LvsGpuDeviceInfo* out_gpus, int max_gpus);

/* Engine lifecycle */
LVS_API LvsSenderHandle* lvs_create(void);
LVS_API void             lvs_destroy(LvsSenderHandle* h);
LVS_API int              lvs_start(LvsSenderHandle* h, const LvsEngineConfig* cfg);
LVS_API void             lvs_stop(LvsSenderHandle* h);
LVS_API int              lvs_save_config(LvsSenderHandle* h);
LVS_API int              lvs_load_config(const char* path_or_empty, LvsEngineConfig* inout_cfg);

/* Per-slot live configuration & transmission controls (0..8) */
LVS_API int  lvs_configure_slot(LvsSenderHandle* h, int slot_index, const LvsSlotConfig* cfg);
LVS_API int  lvs_get_slot_config(LvsSenderHandle* h, int slot_index, LvsSlotConfig* out_cfg);
LVS_API int  lvs_set_slot_transmitting(LvsSenderHandle* h, int slot_index, int transmitting);
LVS_API int  lvs_start_all_enabled_slots(LvsSenderHandle* h);
LVS_API int  lvs_stop_all_slots(LvsSenderHandle* h);
LVS_API int  lvs_force_slot_keyframe(LvsSenderHandle* h, int slot_index);

/* Status, Telemetry & Zero-Copy Local 3x3 Preview */
LVS_API int  lvs_get_slot_status(LvsSenderHandle* h, int slot_index, LvsSlotStatus* out_status);
LVS_API int  lvs_get_telemetry(LvsSenderHandle* h, LvsEngineTelemetry* out_tel);
LVS_API int  lvs_acquire_slot_preview(LvsSenderHandle* h,
                                      int slot_index,
                                      uint64_t after_seq,
                                      LvsPreviewFrameView* out_view);
LVS_API void lvs_release_slot_preview(LvsSenderHandle* h, const LvsPreviewFrameView* view);

#ifdef __cplusplus
}
#endif
