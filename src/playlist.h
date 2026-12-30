#pragma once

#include <string>
#include <vector>

// 播放列表的纯逻辑部分：扫描文件夹、排序、打乱。
// 不依赖 libobs，可以单独编译做单元测试（见 tests/playlist_test.cpp）。
namespace folder_playlist {

enum class OrderMode : int {
	Forward = 0, // 正序：按文件名自然排序（2.mp4 排在 10.mp4 前面）
	Reverse = 1, // 倒序
	Shuffle = 2, // 乱序：整份列表随机打乱，一轮内不重复
};

// 是否是受支持的视频文件扩展名（不区分大小写）
bool is_video_file(const std::string &path);

// 扫描文件夹里的视频文件，返回绝对路径列表（按文件名自然排序、结果确定）。
// 会跳过隐藏文件（以 '.' 开头，含 macOS 的 .DS_Store / ._xxx）。
std::vector<std::string> scan_folder(const std::string &folder, bool recursive);

// 自然排序比较（"2.mp4" < "10.mp4"），只比较文件名部分，大小写不敏感
bool natural_less(const std::string &a, const std::string &b);

// 对文件列表按文件名做自然排序（不改变内容，只改变顺序）
void sort_natural(std::vector<std::string> &files);

// 倒序
void reverse_order(std::vector<std::string> &files);

// 随机打乱。avoid_first 非空时，保证打乱后第一个元素不等于 avoid_first
// （循环播放时避免和上一轮最后一个视频连着重播同一个）
void shuffle_order(std::vector<std::string> &files, const std::string &avoid_first = std::string());

// 无限循环进入下一轮时重新洗牌（用于乱序无限循环）：
// 保证一轮内不重复、排列与上一轮不完全相同、且本轮第一个不等于上一轮最后一个。
void reshuffle_next_round(std::vector<std::string> &files);

} // namespace folder_playlist
