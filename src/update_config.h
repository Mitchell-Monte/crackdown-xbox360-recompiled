#pragma once

#include <filesystem>

#include "updater/update_controller.h"

namespace crackdown {

// False when the build has no update repository (CRACKDOWN_UPDATE_REPO): the launcher then never checks.
bool UpdatesEnabled();
trg::update::UpdateConfig MakeUpdateConfig(const std::filesystem::path& install_dir);

}  // namespace crackdown
