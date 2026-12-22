#pragma once
// ONNX 配置的落盘（key=value 文本，插件本体和 Qt 面板共用一份）
//
// 不用 obs_data / QSettings 的原因：插件本体不是 Qt 编的（-DAPOE_WITH_EDITOR 才带 Qt），
// 面板又拿不到 obs_module_config_path 的语义；两边都只用标准库读写一个 ini，
// 是最不容易出事的分法。文件里不出现行内注释，值里也不放换行。
#include "onnx_stage.hpp"

#include <string>

namespace apoe {
namespace onnx {

// 默认路径：<APOE_ONNX_CFG> 环境变量 > $XDG_CONFIG_HOME/obs-studio/plugin_config/
// obs-prproj-source/onnx.ini > ~/.config/... 同路径；Windows 用 %APPDATA%
std::string default_cfg_path();

bool save_cfg(const std::string &path, const Cfg &cfg, std::string &err);
bool load_cfg(const std::string &path, Cfg &cfg, std::string &err);

}  // namespace onnx
}  // namespace apoe
