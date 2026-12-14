#pragma once
// Persistent configuration store for LanVid Sender (9 slots + network preferences).

#include <string>

#include "lanvid_sender/sender_c_api.h"

namespace lvs {

std::string resolve_default_sender_config_path();
bool save_engine_config_file(const std::string& path, const LvsEngineConfig& cfg);
bool load_engine_config_file(const std::string& path, LvsEngineConfig& inout_cfg);

}  // namespace lvs
