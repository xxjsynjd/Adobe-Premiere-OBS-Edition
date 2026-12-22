#pragma once
// 片段上挂的效果插件：存到工程旁边的侧车文件 <工程>.apoe-fx.ini。
//
// 为什么不写回 prproj：Premiere 的工程里没有"外部效果插件"这种东西，
// 硬塞节点只会让 PR 打不开。所以"哪一段挂了哪个效果、参数多少"单独存，
// 打开工程时按 ObjectID 认回来（没有 ObjectID 的按片段序号兜底）。
#include <string>

#include "prproj.hpp"

namespace apoe {
namespace editor {

bool save_clip_fx(const std::string &proj_path, const pr::Timeline &tl, std::string &err);
bool load_clip_fx(const std::string &proj_path, pr::Timeline &tl, std::string &err);

// 侧车路径：<proj>.apoe-fx.ini
std::string clip_fx_path(const std::string &proj_path);

}  // namespace editor
}  // namespace apoe
