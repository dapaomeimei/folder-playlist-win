#include "playlist.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <random>
#include <system_error>

namespace fs = std::filesystem;

namespace folder_playlist {

namespace {

std::string to_lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

// 将 std::filesystem::path 转成 UTF-8 std::string（Windows 中文路径必须用 u8path/u8string，不能直接用 ANSI string()）
std::string path_to_u8(const fs::path &p, bool slash_normalize = false)
{
	std::string s = p.u8string();
	if (slash_normalize)
		std::replace(s.begin(), s.end(), '\\', '/');
	return s;
}

bool is_digit(char c)
{
	return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

// 比较两个只含文件名的字符串，数字段按数值比较
int natural_compare(const std::string &a, const std::string &b)
{
	size_t i = 0;
	size_t j = 0;

	while (i < a.size() && j < b.size()) {
		if (is_digit(a[i]) && is_digit(b[j])) {
			const size_t si = i;
			const size_t sj = j;
			while (i < a.size() && is_digit(a[i]))
				++i;
			while (j < b.size() && is_digit(b[j]))
				++j;

			// 跳过前导 0 再比有效位数
			size_t ai = si;
			size_t bj = sj;
			while (ai + 1 < i && a[ai] == '0')
				++ai;
			while (bj + 1 < j && b[bj] == '0')
				++bj;

			const size_t la = i - ai;
			const size_t lb = j - bj;
			if (la != lb)
				return la < lb ? -1 : 1;

			const int cmp = a.compare(ai, la, b, bj, lb);
			if (cmp != 0)
				return cmp < 0 ? -1 : 1;

			// 数值相同：前导 0 少的排前面
			if ((i - si) != (j - sj))
				return (i - si) < (j - sj) ? -1 : 1;
		} else {
			const char ca = static_cast<char>(std::tolower(static_cast<unsigned char>(a[i])));
			const char cb = static_cast<char>(std::tolower(static_cast<unsigned char>(b[j])));
			if (ca != cb)
				return ca < cb ? -1 : 1;
			++i;
			++j;
		}
	}

	if (i == a.size() && j == b.size())
		return 0;
	return i == a.size() ? -1 : 1;
}

} // namespace

bool is_video_file(const std::string &path)
{
	static const char *const kExtensions[] = {
		".mp4", ".m4v", ".mov", ".mkv", ".avi", ".webm", ".flv", ".f4v",
		".ts",  ".m2ts", ".mts", ".mpg", ".mpeg", ".mxf", ".wmv", ".3gp",
	};

	const std::string ext = to_lower(path_to_u8(fs::u8path(path).extension()));
	for (const char *e : kExtensions) {
		if (ext == e)
			return true;
	}
	return false;
}

std::vector<std::string> scan_folder(const std::string &folder, bool recursive)
{
	std::vector<std::string> result;
	if (folder.empty())
		return result;

	std::error_code ec;
	const fs::path root = fs::u8path(folder);
	if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec)
		return result;

	auto add_entry = [&result](const fs::directory_entry &entry) {
		std::error_code ec2;
		if (!entry.is_regular_file(ec2) || ec2)
			return;

		const std::string name = path_to_u8(entry.path().filename());
		if (name.empty() || name[0] == '.') // 跳过隐藏文件
			return;
		if (!is_video_file(name))
			return;

		std::error_code ec3;
		const fs::path abs = fs::absolute(entry.path(), ec3);
		result.push_back(path_to_u8(ec3 ? entry.path().lexically_normal() : abs.lexically_normal(), true));
	};

	if (recursive) {
		fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
		const fs::recursive_directory_iterator end;
		for (; !ec && it != end; it.increment(ec)) {
			const fs::directory_entry &entry = *it;
			std::error_code ec2;
			if (entry.is_directory(ec2) && !ec2) {
				const std::string name = path_to_u8(entry.path().filename());
				if (!name.empty() && name[0] == '.')
					it.disable_recursion_pending(); // 不进隐藏目录
				continue;
			}
			add_entry(entry);
		}
	} else {
		fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
		const fs::directory_iterator end;
		for (; !ec && it != end; it.increment(ec))
			add_entry(*it);
	}

	sort_natural(result);
	return result;
}

bool natural_less(const std::string &a, const std::string &b)
{
	return natural_compare(a, b) < 0;
}

void sort_natural(std::vector<std::string> &files)
{
	std::sort(files.begin(), files.end(), [](const std::string &x, const std::string &y) {
		const std::string xn = path_to_u8(fs::u8path(x).filename());
		const std::string yn = path_to_u8(fs::u8path(y).filename());
		const int cmp = natural_compare(xn, yn);
		if (cmp != 0)
			return cmp < 0;
		return x < y; // 同名文件（不同子目录）用完整路径兜底，保证顺序稳定
	});
}

void reverse_order(std::vector<std::string> &files)
{
	std::reverse(files.begin(), files.end());
}

void shuffle_order(std::vector<std::string> &files, const std::string &avoid_first)
{
	if (files.size() < 2)
		return;

	static thread_local std::mt19937 rng(std::random_device{}());
	std::shuffle(files.begin(), files.end(), rng);

	if (!avoid_first.empty() && files.front() == avoid_first) {
		std::uniform_int_distribution<size_t> dist(1, files.size() - 1);
		std::swap(files.front(), files[dist(rng)]);
	}
}

void reshuffle_next_round(std::vector<std::string> &files)
{
	if (files.size() < 2)
		return;

	const std::vector<std::string> prev = files;
	const std::string last = prev.back();
	// 仅 2 个文件时“排列不同”与“首尾不衔接重复”无法同时满足，优先保证每轮顺序不同；
	// 3 个及以上文件同时满足：排列与上一轮不同 且 本轮第一个 != 上一轮最后一个。
	const std::string avoid = files.size() > 2 ? last : std::string();
	for (int attempt = 0; attempt < 64; ++attempt) {
		shuffle_order(files, avoid);
		if (files != prev)
			return;
	}

	if (files == prev)
		std::swap(files[0], files[1]);
}

} // namespace folder_playlist
