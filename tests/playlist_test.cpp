// 播放列表纯逻辑的单元测试（不依赖 libobs）
// 编译运行：scripts/test-playlist.sh

#include "../src/playlist.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int g_failures = 0;

#define CHECK(cond)                                                              \
	do {                                                                     \
		if (!(cond)) {                                                   \
			std::cout << "  [FAIL] " #cond " (" << __LINE__ << ")"   \
				  << std::endl;                                  \
			++g_failures;                                            \
		}                                                                \
	} while (0)

static void touch(const fs::path &p)
{
	std::ofstream f(p, std::ios::binary);
	f << "x";
}

static std::string base_name(const std::string &p)
{
	return fs::path(p).filename().string();
}

static void test_scan()
{
	const fs::path root = fs::temp_directory_path() / "folder_playlist_test_scan";
	fs::remove_all(root);
	fs::create_directories(root / "sub");
	fs::create_directories(root / ".hidden_dir");

	touch(root / "10.mp4");
	touch(root / "2.mp4");
	touch(root / "1.mp4");
	touch(root / "b.MKV");
	touch(root / "A.mov");
	touch(root / "notes.txt");
	touch(root / ".hidden.mp4");
	touch(root / "sub" / "3.mp4");
	touch(root / ".hidden_dir" / "4.mp4");

	auto flat = folder_playlist::scan_folder(root.string(), false);
	std::vector<std::string> expect_flat = {"1.mp4", "2.mp4", "10.mp4", "A.mov", "b.MKV"};
	CHECK(flat.size() == expect_flat.size());
	for (size_t i = 0; i < flat.size() && i < expect_flat.size(); ++i) {
		std::cout << "  flat[" << i << "] = " << base_name(flat[i]) << std::endl;
		CHECK(base_name(flat[i]) == expect_flat[i]);
	}

	auto rec = folder_playlist::scan_folder(root.string(), true);
	CHECK(rec.size() == expect_flat.size() + 1);
	bool has_sub = false;
	for (auto &f : rec)
		has_sub |= (base_name(f) == "3.mp4");
	CHECK(has_sub);

	CHECK(folder_playlist::scan_folder("", false).empty());
	CHECK(folder_playlist::scan_folder("/no/such/folder/xyz", false).empty());

	// 倒序
	auto rev = flat;
	folder_playlist::reverse_order(rev);
	CHECK(rev.front() == flat.back() && rev.back() == flat.front());

	// 乱序：元素集合不变，且避免首元素
	for (int i = 0; i < 200; ++i) {
		auto sh = flat;
		const std::string avoid = flat.back();
		folder_playlist::shuffle_order(sh, avoid);
		CHECK(sh.size() == flat.size());
		CHECK(std::set<std::string>(sh.begin(), sh.end()) == std::set<std::string>(flat.begin(), flat.end()));
		CHECK(sh.front() != avoid);
	}

	fs::remove_all(root);
}

static void test_natural()
{
	CHECK(folder_playlist::natural_less("2.mp4", "10.mp4"));
	CHECK(!folder_playlist::natural_less("10.mp4", "2.mp4"));
	CHECK(!folder_playlist::natural_less("a.mp4", "a.mp4"));
	CHECK(folder_playlist::natural_less("a.mp4", "b.mp4"));
	CHECK(folder_playlist::natural_less("A.mp4", "b.mp4")); // 大小写不敏感
	CHECK(folder_playlist::natural_less("ep2-1.mp4", "ep2-10.mp4"));
}

static void test_reshuffle()
{
	// 2 个元素时排列组合只有 2 种，优先验证“相邻两轮排列严格不同”
	std::vector<std::string> two = {"a.mp4", "b.mp4"};
	for (int i = 0; i < 5000; ++i) {
		const std::vector<std::string> prev = two;
		folder_playlist::reshuffle_next_round(two);
		CHECK(two != prev);
		CHECK(std::set<std::string>(two.begin(), two.end()) == std::set<std::string>(prev.begin(), prev.end()));
	}

	// 3 个及以上元素：排列不同 与 首尾不重复衔接 同时满足
	std::vector<std::string> five = {"1.mp4", "2.mp4", "3.mp4", "4.mp4", "5.mp4"};
	int changed_count = 0;
	for (int i = 0; i < 20000; ++i) {
		const std::vector<std::string> prev = five;
		const std::string last = prev.back();
		folder_playlist::reshuffle_next_round(five);
		CHECK(five != prev);
		CHECK(five.front() != last);
		CHECK(std::set<std::string>(five.begin(), five.end()) == std::set<std::string>(prev.begin(), prev.end()));
		changed_count += (five != prev) ? 1 : 0;
	}
	CHECK(changed_count == 20000);
}

int main()
{
	std::cout << "== test_natural ==" << std::endl;
	test_natural();
	std::cout << "== test_scan ==" << std::endl;
	test_scan();
	std::cout << "== test_reshuffle ==" << std::endl;
	test_reshuffle();

	if (g_failures == 0) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	std::cout << g_failures << " TEST(S) FAILED" << std::endl;
	return 1;
}
