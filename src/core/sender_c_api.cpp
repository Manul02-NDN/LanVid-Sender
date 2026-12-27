#include "lanvid_sender/sender_c_api.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "audio/audio_input.hpp"
#include "capture/physical_camera.hpp"
#include "capture/preview_mailbox.hpp"
#include "config/sender_config_store.hpp"
#include "core/sender_engine_impl.hpp"

struct LvsSenderHandle {
    lvs::SenderEngineImpl impl;
};

extern "C" {

int lvs_check_abi_compatibility(int major, int minor) {
    return (major == LVS_VERSION_MAJOR && minor <= LVS_VERSION_MINOR) ? 1 : 0;
}

void lvs_default_slot_config(int slot_index, LvsSlotConfig* out_cfg) {
    if (!out_cfg) return;
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    const int idx                = std::clamp(slot_index, 0, LVS_MAX_SLOTS - 1);
    out_cfg->enabled             = 0u;
    out_cfg->auto_start_tx       = 1u;
    out_cfg->protocol_mode       = LVS_PROTO_ULLC_AUTO;
    out_cfg->lvsp_codec          = LVS_CODEC_DCT;
    std::snprintf(out_cfg->camera_name, sizeof(out_cfg->camera_name), "Cam %d", idx + 1);
    std::snprintf(out_cfg->audio_device_id, sizeof(out_cfg->audio_device_id), "auto");
    const bool eco               = lvs::detect_weak_hardware();
    out_cfg->width               = eco ? 1280 : 1920;
    out_cfg->height              = eco ? 720 : 1080;
    out_cfg->fps                 = eco ? 30 : 60;
    out_cfg->on_air_kbps         = eco ? 15000u : 35000u;
    out_cfg->preview_kbps        = eco ? 6000u : 12000u;
    out_cfg->auto_tally_bitrate  = 1u;
    out_cfg->gpu_device_index    = -1; // Auto Multi-GPU Balance
    out_cfg->rotation_deg        = 0;
    out_cfg->mirror_horizontal   = 0u;
    out_cfg->audio_muted         = 0u;
    out_cfg->audio_gain_db       = 0.0f;
    std::snprintf(out_cfg->dest_ip, sizeof(out_cfg->dest_ip), "127.0.0.1");
    out_cfg->dest_port           = 5006u;
    out_cfg->preferred_lvsp_port = static_cast<uint16_t>(5029 + idx);
}

void lvs_default_engine_config(LvsEngineConfig* out_cfg) {
    if (!out_cfg) return;
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->show_virtual_cameras = 0u;
    out_cfg->enable_local_preview = 1u;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        lvs_default_slot_config(i, &out_cfg->slots[i]);
    }
}

int lvs_enumerate_physical_cameras(int include_virtual,
                                   LvsPhysicalCameraInfo* out_cams,
                                   int max_cams) {
    const auto cams = lvs::enumerate_all_cameras(include_virtual != 0);
    if (!out_cams || max_cams <= 0) return static_cast<int>(cams.size());
    const int n = std::min<int>(static_cast<int>(cams.size()), max_cams);
    for (int i = 0; i < n; ++i) out_cams[i] = cams[size_t(i)];
    return n;
}

int lvs_enumerate_audio_inputs(LvsAudioInputInfo* out_inputs, int max_inputs) {
    const auto inps = lvs::enumerate_all_audio_inputs();
    if (!out_inputs || max_inputs <= 0) return static_cast<int>(inps.size());
    const int n = std::min<int>(static_cast<int>(inps.size()), max_inputs);
    for (int i = 0; i < n; ++i) out_inputs[i] = inps[size_t(i)];
    return n;
}

int lvs_enumerate_gpus(LvsGpuDeviceInfo* out_gpus, int max_gpus) {
#if defined(LVS_HAS_ULLC_TX)
    const uint32_t cnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
    if (cnt > 0u) {
        if (!out_gpus || max_gpus <= 0) return static_cast<int>(cnt);
        const int n = std::min<int>(static_cast<int>(cnt), max_gpus);
        for (int i = 0; i < n; ++i) {
            std::memset(&out_gpus[i], 0, sizeof(out_gpus[i]));
            out_gpus[i].index                = i;
            out_gpus[i].supports_vulkan_ullc = 1u;
            const std::string nm = ullc::UllcDesktopLiveTransmitter::vulkan_device_name(uint32_t(i));
            std::snprintf(out_gpus[i].name, sizeof(out_gpus[i].name), "%s", nm.c_str());
        }
        return n;
    }
#endif
    if (!out_gpus || max_gpus <= 0) return 1;
    std::memset(&out_gpus[0], 0, sizeof(out_gpus[0]));
    out_gpus[0].index                = 0;
    out_gpus[0].supports_vulkan_ullc = 0u;
    std::snprintf(out_gpus[0].name, sizeof(out_gpus[0].name), "%s", "CPU Software (ULLC v12.2 / OS HW Codec)");
    return 1;
}

LvsSenderHandle* lvs_create(void) {
    return new (std::nothrow) LvsSenderHandle();
}

void lvs_destroy(LvsSenderHandle* h) {
    delete h;
}

int lvs_start(LvsSenderHandle* h, const LvsEngineConfig* cfg) {
    if (!h || !cfg) return LVS_ERR_INVALID_ARG;
    return h->impl.start(*cfg);
}

void lvs_stop(LvsSenderHandle* h) {
    if (h) h->impl.stop();
}

int lvs_save_config(LvsSenderHandle* h) {
    return h ? h->impl.save_config() : LVS_ERR_INVALID_ARG;
}

int lvs_load_config(const char* path_or_empty, LvsEngineConfig* inout_cfg) {
    if (!inout_cfg) return LVS_ERR_INVALID_ARG;
    const std::string p = (path_or_empty && *path_or_empty)
                              ? std::string(path_or_empty)
                              : lvs::resolve_default_sender_config_path();
    return lvs::load_engine_config_file(p, *inout_cfg) ? LVS_OK : LVS_ERR_INTERNAL;
}

int lvs_configure_slot(LvsSenderHandle* h, int slot_index, const LvsSlotConfig* cfg) {
    if (!h || !cfg) return LVS_ERR_INVALID_ARG;
    return h->impl.configure_slot(slot_index, *cfg);
}

int lvs_get_slot_config(LvsSenderHandle* h, int slot_index, LvsSlotConfig* out_cfg) {
    if (!h || !out_cfg) return LVS_ERR_INVALID_ARG;
    return h->impl.get_slot_config(slot_index, *out_cfg);
}

int lvs_set_slot_transmitting(LvsSenderHandle* h, int slot_index, int transmitting) {
    if (!h) return LVS_ERR_INVALID_ARG;
    return h->impl.set_slot_transmitting(slot_index, transmitting != 0);
}

int lvs_start_all_enabled_slots(LvsSenderHandle* h) {
    return h ? h->impl.start_all_enabled_slots() : LVS_ERR_INVALID_ARG;
}

int lvs_stop_all_slots(LvsSenderHandle* h) {
    return h ? h->impl.stop_all_slots() : LVS_ERR_INVALID_ARG;
}

int lvs_force_slot_keyframe(LvsSenderHandle* h, int slot_index) {
    return h ? h->impl.force_slot_keyframe(slot_index) : LVS_ERR_INVALID_ARG;
}

int lvs_get_slot_status(LvsSenderHandle* h, int slot_index, LvsSlotStatus* out_status) {
    if (!h || !out_status) return LVS_ERR_INVALID_ARG;
    return h->impl.get_slot_status(slot_index, *out_status);
}

int lvs_get_telemetry(LvsSenderHandle* h, LvsEngineTelemetry* out_tel) {
    if (!h || !out_tel) return LVS_ERR_INVALID_ARG;
    return h->impl.get_telemetry(*out_tel);
}

int lvs_acquire_slot_preview(LvsSenderHandle* h,
                             int slot_index,
                             uint64_t after_seq,
                             LvsPreviewFrameView* out_view) {
    if (!h || !out_view) return LVS_ERR_INVALID_ARG;
    return h->impl.acquire_slot_preview(slot_index, after_seq, *out_view) ? LVS_OK : LVS_ERR_NOT_RUNNING;
}

void lvs_release_slot_preview(LvsSenderHandle* h, const LvsPreviewFrameView* view) {
    (void)h;
    lvs::PreviewMailbox::release(view);
}

}  // extern "C"
