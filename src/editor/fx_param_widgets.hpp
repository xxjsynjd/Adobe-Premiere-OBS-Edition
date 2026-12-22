#pragma once
// 按 fx::ParamSpec 自动生成参数控件（效果插件面板和「效果控件」共用一份，
// 免得两处的控件类型、取值范围各说各话）。
#include <QWidget>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "fx/fx_plugin.hpp"

namespace apoe {
namespace editor {

// 生成一个装着 QFormLayout 的容器；vals 提供初值也接收改动（可为空指针 = 只读展示）。
QWidget *make_param_form(QWidget *parent, const std::vector<fx::ParamSpec> &specs,
                         std::map<std::string, std::string> *vals,
                         const std::function<void()> &on_changed);

}  // namespace editor
}  // namespace apoe
