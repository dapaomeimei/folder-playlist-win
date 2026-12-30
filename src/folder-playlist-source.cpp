// 文件夹视频播放列表源 (folder_playlist_source) — v0.4.1
//
// 生命周期管理全部在图形线程（video_tick / video_render）内完成，与 OBS 自带源一致、稳定可靠：
//   1. 切歌预热保护（根治黑帧闪跳的核心）：
//      OBS 的异步源（ffmpeg_source）在解码线程把首帧塞进 CPU 队列时 base_width 就会 >0，
//      但 GPU 纹理 async_textures 要等下一次渲染 obs_source_update_async_video 才真正上传。
//      本插件在切换前先在不可见离屏纹理里把新子源实际画出来，累计画满至少 2 帧后才允许提升切换，
//      确保切换/淡化的第一帧起新子源 GPU 纹理里就有真实画面。
//   2. A/B 交叉淡化（Crossfade）：新子源就绪后从旧子源画面平滑淡入新画面（默认 250ms，可调/设 0 硬切），
//      旧子源在淡化期间继续渲染其最后一帧，淡化结束后才销毁旧子源。音频通过原子指针一次性切换不叠音。
//   3. 单线程引用配对：video_render 里 get_ref 的临时引用在 video_render 返回前 release，而 struct
//      持有的所有权引用只会在同一 graphics 线程的 video_tick / destroy 中释放，绝无跨线程归零析构风险。
//   4. 循环模式：整轮无限循环（乱序每轮重洗）/ 单曲原生无限循环 / 播一轮停止。

#include "folder-playlist-source.h"
#include "playlist.h"

#include <obs.h>
#include <util/base.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr const char *kTag = "[folder-playlist]";
constexpr const char *kSourceId = "folder_playlist_source";
constexpr const char *kChildSourceId = "ffmpeg_source";

enum class InactiveMode : int {
	StopAndRelease = 0,
	PauseKeepAlive = 1,
	KeepPlaying = 2,
};

enum class LoopMode : int {
	ListLoop = 0,
	SingleLoop = 1,
	NoLoop = 2,
};

constexpr float kOpenGraceSeconds = 0.4f;  // 新当前子源起播后的 ENDED 保护期
constexpr float kNextTimeoutSec = 4.0f;    // 下一个子源预热超时上限
#define FP_TRACE(...) ((void)0)

constexpr int kDefaultFadeMs = 250;

static const char *kCrossfadeEffectSource = R"FX(uniform float4x4 ViewProj;
uniform texture2d image_a;
uniform texture2d image_b;
uniform float progress;

sampler_state def_sampler {
	Filter   = Linear;
	AddressU = Clamp;
	AddressV = Clamp;
};

struct VertInOut {
	float4 pos : POSITION;
	float2 uv  : TEXCOORD0;
};

VertInOut VSDefault(VertInOut vert_in)
{
	VertInOut vert_out;
	vert_out.pos = mul(float4(vert_in.pos.xyz, 1.0), ViewProj);
	vert_out.uv  = vert_in.uv;
	return vert_out;
}

float4 PSCrossfade(VertInOut vert_in) : TARGET
{
	float4 a = image_a.Sample(def_sampler, vert_in.uv);
	float4 b = image_b.Sample(def_sampler, vert_in.uv);
	return lerp(a, b, saturate(progress));
}

technique DrawCrossfade
{
	pass
	{
		vertex_shader = VSDefault(vert_in);
		pixel_shader  = PSCrossfade(vert_in);
	}
}
)FX";

struct folder_playlist_source {
	obs_source_t *source = nullptr;

	// 以下字段均在 graphics 线程（video_tick/video_render）或回调短暂加 media_mutex 访问。
	// struct 所有权引用只在 graphics 线程释放。
	std::mutex media_mutex;
	obs_source_t *media = nullptr;      // 当前正在显示的子源（struct 所有权引用 ×1）
	obs_source_t *next_media = nullptr; // 正在后台预热的新子源（struct 所有权引用 ×1）
	obs_source_t *fade_from = nullptr;  // 交叉淡化期间淡出的旧子源（struct 所有权引用 ×1）
	std::string next_path;
	float next_age = 0.0f;
	int next_warm_frames = 0;           // next_media 在离屏纹理已实际画出的帧数
	bool next_seek_done = false;        // next_media 是否已完成起点定位（片头/随机百分比）
	int64_t next_stop_at_ms = 0;        // next_media 计划切走游标（0=按原生 ENDED 切）
	int64_t media_stop_at_ms = 0;       // 当前 media 计划切走游标（0=按原生 ENDED 切）
	float seek_settle_sec = 0.0f;       // 起点跳转后的游标稳定保护计时
	std::string loaded_path;
	float since_load_sec = 0.0f;
	float fade_progress = 1.0f;         // 1 = 无淡化

	// 音频出口原子指针：只有 audio_media 指向的子源声音才会被转发
	std::atomic<obs_source_t *> audio_media{nullptr};

	// 用户设置（mutex 保护，锁顺序只允许 media_mutex -> mutex）
	std::mutex mutex;
	std::string folder;
	folder_playlist::OrderMode order = folder_playlist::OrderMode::Forward;
	LoopMode loop_mode = LoopMode::ListLoop;
	bool include_subfolders = false;
	bool hw_decode = true;
	int fade_ms = kDefaultFadeMs;
	int skip_head_sec = 0;
	int skip_tail_sec = 0;
	int play_percent = 0;
	InactiveMode inactive_mode = InactiveMode::StopAndRelease;
	bool initialized = false;

	std::vector<std::string> files;
	size_t index = 0;
	bool finished = false;
	bool auto_paused = false; // 切出场景自动暂停（仅 PauseKeepAlive）
	bool user_stopped = false;

	// 音频转发队列
	struct queued_audio {
		uint32_t frames = 0;
		uint64_t timestamp = 0;
		std::vector<float> planes[MAX_AV_PLANES];
	};
	std::mutex audio_mutex;
	std::condition_variable audio_cv;
	std::deque<queued_audio> audio_queue;
	std::thread audio_thread;
	bool audio_stop = false;

	// 图形资源（graphics 线程）
	gs_texrender_t *tr_a = nullptr;
	gs_texrender_t *tr_b = nullptr;
	gs_texrender_t *tr_warm = nullptr;
	gs_effect_t *fade_effect = nullptr;
	bool fade_effect_tried = false;
};

void clear_audio_queue(folder_playlist_source *s)
{
	std::lock_guard<std::mutex> lock(s->audio_mutex);
	s->audio_queue.clear();
}

bool is_source_active(folder_playlist_source *s)
{
	return obs_source_active(s->source);
}

void on_child_audio(void *param, obs_source_t *child, const struct audio_data *audio, bool muted);

void release_child_slot(folder_playlist_source *s, obs_source_t *&slot)
{
	if (!slot)
		return;
	obs_source_remove_audio_capture_callback(slot, on_child_audio, s);
	obs_source_remove_active_child(s->source, slot);
	obs_source_release(slot);
	slot = nullptr;
}

void release_all_children(folder_playlist_source *s)
{
	release_child_slot(s, s->next_media);
	release_child_slot(s, s->fade_from);
	release_child_slot(s, s->media);
	s->next_path.clear();
	s->loaded_path.clear();
	s->next_warm_frames = 0;
	s->next_age = 0.0f;
	s->next_seek_done = false;
	s->next_stop_at_ms = 0;
	s->media_stop_at_ms = 0;
	s->seek_settle_sec = 0.0f;
	s->fade_progress = 1.0f;
	s->audio_media.store(nullptr, std::memory_order_release);
}

obs_data_t *make_child_settings(const std::string &path, bool hw_decode, bool native_loop)
{
	obs_data_t *settings = obs_data_create();
	obs_data_set_bool(settings, "is_local_file", true);
	obs_data_set_bool(settings, "looping", native_loop);
	obs_data_set_bool(settings, "clear_on_media_end", false);
	obs_data_set_bool(settings, "restart_on_activate", false);
	obs_data_set_bool(settings, "close_when_inactive", false);
	obs_data_set_bool(settings, "hw_decode", hw_decode);
	obs_data_set_string(settings, "local_file", path.c_str());
	return settings;
}

double rand_unit()
{
	static thread_local std::mt19937_64 rng(std::random_device{}());
	return std::uniform_real_distribution<double>(0.0, 1.0)(rng);
}

// 预热子源时长可用后执行起点定位（必须在 graphics 线程且持有 media_mutex 下调用）：
//   play_percent > 0：随机起点播 play_percent% 时长（忽略跳过片头/片尾设置）
//   play_percent == 0：按 skip_head_sec 跳过片头、skip_tail_sec 提前切走片尾
// 定位完成后才允许晋升，确保淡入的第一帧已是定位后的画面。
void apply_entry_seek_locked(folder_playlist_source *s)
{
	if (!s->next_media || s->next_seek_done)
		return;
	const int64_t dur_ms = obs_source_media_get_duration(s->next_media);
	if (dur_ms <= 0)
		return; // 媒体头信息尚未解析完成，下帧再试

	int pct = 0, head_sec = 0, tail_sec = 0;
	LoopMode loop_mode = LoopMode::ListLoop;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		pct = s->play_percent;
		head_sec = s->skip_head_sec;
		tail_sec = s->skip_tail_sec;
		loop_mode = s->loop_mode;
	}

	s->next_stop_at_ms = 0;
	s->next_seek_done = true;

	// 单曲循环走原生内部回卷，不启用列表截停/随机起点逻辑
	if (loop_mode == LoopMode::SingleLoop)
		return;

	if (pct > 0) {
		pct = std::max(1, std::min(100, pct));
		const int64_t seg_ms = dur_ms * pct / 100;
		if (dur_ms < 500 || seg_ms < 200) {
			blog(LOG_INFO, "%s 随机片段模式：视频过短(%lldms)无法切分 %d%%，本条按完整播放", kTag, (long long)dur_ms, pct);
			return;
		}
		const int64_t max_start_ms = dur_ms - seg_ms;
		const int64_t start_ms = max_start_ms > 0 ? static_cast<int64_t>(rand_unit() * max_start_ms) : 0;
		obs_source_media_set_time(s->next_media, start_ms);
		s->next_stop_at_ms = start_ms + seg_ms;
		blog(LOG_INFO, "%s 随机片段：时长 %lldms 只播 %d%%（%lldms），随机起点 %lldms -> 到 %lldms 切下一个（忽略片头片尾设置）",
		     kTag, (long long)dur_ms, pct, (long long)seg_ms, (long long)start_ms, (long long)s->next_stop_at_ms);
		return;
	}

	const int64_t head_ms = head_sec * 1000LL;
	const int64_t tail_ms = tail_sec * 1000LL;
	if (head_ms <= 0 && tail_ms <= 0)
		return;

	if (head_ms + tail_ms + 500 >= dur_ms) {
		blog(LOG_INFO, "%s 跳过片头(%d秒)+片尾(%d秒)超过或接近视频总长(%lldms)，本视频自动忽略跳过",
		     kTag, head_sec, tail_sec, (long long)dur_ms);
		return;
	}

	if (head_ms > 0)
		obs_source_media_set_time(s->next_media, head_ms);
	if (tail_ms > 0)
		s->next_stop_at_ms = dur_ms - tail_ms;
	blog(LOG_INFO, "%s 片头片尾跳过：起点 %lldms，提前切走游标 %lldms",
	     kTag, (long long)head_ms, (long long)s->next_stop_at_ms);
}

// 启动新子源预热（不触碰正在显示的 media）。调用方持有 media_mutex 且在 graphics 线程
void start_next_load_locked(folder_playlist_source *s)
{
	std::string path;
	bool hw = true, native_loop = false;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		if (s->files.empty() || s->index >= s->files.size())
			return;
		path = s->files[s->index];
		hw = s->hw_decode;
		native_loop = (s->loop_mode == LoopMode::SingleLoop);
	}
	s->user_stopped = false;

	// 若已有旧的预热子源直接替换
	release_child_slot(s, s->next_media);

	obs_data_t *settings = make_child_settings(path, hw, native_loop);
	obs_source_t *child = obs_source_create_private(kChildSourceId, "folder-playlist-media", settings);
	obs_data_release(settings);
	if (!child) {
		blog(LOG_ERROR, "%s 无法创建内部媒体源", kTag);
		return;
	}

	s->next_media = child;
	s->next_path = path;
	s->next_age = 0.0f;
	s->next_warm_frames = 0;
	s->next_seek_done = false;
	s->next_stop_at_ms = 0;
	s->since_load_sec = 0.0f; // 投递后立即清零，防止旧 media 的 ENDED 每帧重复触发

	obs_source_add_active_child(s->source, child);
	obs_source_add_audio_capture_callback(child, on_child_audio, s);
	// 私有子源创建瞬间 show_refs==0，ffmpeg_source 不会自启播放；激活后需显式起播一次
	obs_source_media_play_pause(child, false);
}

void play_current_index(folder_playlist_source *s)
{
	start_next_load_locked(s);
}

// 生命周期同步（每帧在 media_mutex 下调用，graphics 线程）
void sync_lifecycle_locked(folder_playlist_source *s)
{
	InactiveMode mode;
	bool has_files;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		mode = s->inactive_mode;
		has_files = !s->files.empty();
	}
	const bool active = is_source_active(s);

	if (mode == InactiveMode::KeepPlaying || active) {
		if (!has_files || s->user_stopped)
			return;
		// 没有任何当前显示源，也没有在预热的子源 -> 起播当前项
		if (!s->media && !s->next_media) {
			s->auto_paused = false;
			play_current_index(s);
		} else if (s->media && active && s->auto_paused) {
			obs_source_media_play_pause(s->media, false);
			s->auto_paused = false;
			clear_audio_queue(s);
		}
		return;
	}

	if (mode == InactiveMode::StopAndRelease) {
		if (s->media || s->next_media || s->fade_from) {
			release_all_children(s);
			clear_audio_queue(s);
			blog(LOG_INFO, "%s 源已隐藏或切出场景：已停止播放并释放解码器", kTag);
		}
	} else { // PauseKeepAlive
		// 暂停保活：取消未完成的预热，停止淡化，只保留主 media
		if (s->next_media)
			release_child_slot(s, s->next_media);
		if (s->fade_from)
			release_child_slot(s, s->fade_from);
		s->fade_progress = 1.0f;
		if (s->media && !s->auto_paused &&
		    obs_source_media_get_state(s->media) == OBS_MEDIA_STATE_PLAYING) {
			obs_source_media_play_pause(s->media, true);
			s->auto_paused = true;
			clear_audio_queue(s);
			blog(LOG_INFO, "%s 源已隐藏或切出场景：已暂停播放（保留进度）", kTag);
		}
	}
}

// ---------------------------------------------------------------------------
// 声音转发
// ---------------------------------------------------------------------------

void on_child_audio(void *param, obs_source_t *child, const struct audio_data *audio, bool muted)
{
	UNUSED_PARAMETER(muted);
	auto *s = static_cast<folder_playlist_source *>(param);
	if (!s || !audio || audio->frames == 0)
		return;
	if (child != s->audio_media.load(std::memory_order_acquire))
		return;

	audio_t *obs_audio = obs_get_audio();
	if (!obs_audio)
		return;
	const struct audio_output_info *info = audio_output_get_info(obs_audio);
	if (!info)
		return;

	folder_playlist_source::queued_audio block;
	block.frames = audio->frames;
	block.timestamp = audio->timestamp;
	const size_t channels = audio_output_get_channels(obs_audio);
	for (size_t i = 0; i < channels && i < MAX_AV_PLANES; i++) {
		if (!audio->data[i])
			break;
		const float *src = reinterpret_cast<const float *>(audio->data[i]);
		block.planes[i].assign(src, src + audio->frames);
	}

	std::lock_guard<std::mutex> lock(s->audio_mutex);
	constexpr size_t kMaxQueued = 12;
	if (s->audio_queue.size() >= kMaxQueued)
		s->audio_queue.pop_front();
	s->audio_queue.push_back(std::move(block));
	s->audio_cv.notify_one();
}

void audio_pump_loop(folder_playlist_source *s)
{
	for (;;) {
		folder_playlist_source::queued_audio block;
		{
			std::unique_lock<std::mutex> lock(s->audio_mutex);
			s->audio_cv.wait(lock, [s] { return s->audio_stop || !s->audio_queue.empty(); });
			if (s->audio_stop)
				return;
			block = std::move(s->audio_queue.front());
			s->audio_queue.pop_front();
		}

		audio_t *obs_audio = obs_get_audio();
		if (!obs_audio)
			continue;
		const struct audio_output_info *info = audio_output_get_info(obs_audio);
		if (!info)
			continue;

		struct obs_source_audio out = {};
		for (size_t i = 0; i < MAX_AV_PLANES; i++) {
			out.data[i] = block.planes[i].empty()
					      ? nullptr
					      : reinterpret_cast<const uint8_t *>(block.planes[i].data());
		}
		out.frames = block.frames;
		out.timestamp = block.timestamp;
		out.speakers = info->speakers;
		out.format = info->format;
		out.samples_per_sec = info->samples_per_sec;

		obs_source_output_audio(s->source, &out);
	}
}

// ---------------------------------------------------------------------------
// 播放列表逻辑
// ---------------------------------------------------------------------------

void rebuild_playlist(folder_playlist_source *s)
{
	std::string folder;
	folder_playlist::OrderMode order;
	bool recursive;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		folder = s->folder;
		order = s->order;
		recursive = s->include_subfolders;
	}

	std::vector<std::string> files = folder_playlist::scan_folder(folder, recursive);
	if (order == folder_playlist::OrderMode::Reverse)
		folder_playlist::reverse_order(files);
	else if (order == folder_playlist::OrderMode::Shuffle)
		folder_playlist::shuffle_order(files);

	size_t count = files.size();
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		s->files = std::move(files);
		s->index = 0;
		s->finished = false;
	}
	blog(LOG_INFO, "%s 扫描文件夹 \"%s\"：%zu 个视频，顺序=%d", kTag, folder.c_str(), count,
	     static_cast<int>(order));

	// 注意：create/update/按钮都在主线程或图形线程执行，子源所有权引用只属本结构体，直接持锁释放安全
	{
		std::lock_guard<std::mutex> ml(s->media_mutex);
		release_all_children(s);
		clear_audio_queue(s);
		sync_lifecycle_locked(s);
	}
}

void restart_playlist_locked(folder_playlist_source *s)
{
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		if (s->files.empty())
			return;
		if (s->order == folder_playlist::OrderMode::Shuffle)
			folder_playlist::reshuffle_next_round(s->files);
		s->index = 0;
		s->finished = false;
	}
	play_current_index(s);
}

void step_locked(folder_playlist_source *s, int delta)
{
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		const size_t total = s->files.size();
		if (total == 0)
			return;
		if (delta > 0)
			s->index = (s->index + 1) % total;
		else
			s->index = (s->index + total - 1) % total;
		s->finished = false;
	}
	play_current_index(s);
}

// ---------------------------------------------------------------------------
// OBS 源回调
// ---------------------------------------------------------------------------

const char *folder_playlist_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "文件夹视频播放列表";
}

void folder_playlist_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "folder", "");
	obs_data_set_default_int(settings, "order_mode", 0);
	obs_data_set_default_bool(settings, "loop_playlist", true);
	obs_data_set_default_int(settings, "loop_mode", static_cast<int>(LoopMode::ListLoop));
	obs_data_set_default_bool(settings, "include_subfolders", false);
	obs_data_set_default_bool(settings, "hw_decode", true);
	obs_data_set_default_int(settings, "fade_ms", kDefaultFadeMs);
	obs_data_set_default_int(settings, "skip_head_sec", 0);
	obs_data_set_default_int(settings, "skip_tail_sec", 0);
	obs_data_set_default_int(settings, "play_percent", 0);
	obs_data_set_default_int(settings, "inactive_mode", static_cast<int>(InactiveMode::StopAndRelease));
}

bool on_refresh_clicked(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	if (data)
		rebuild_playlist(static_cast<folder_playlist_source *>(data));
	return false;
}

obs_properties_t *folder_playlist_get_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	obs_properties_add_path(props, "folder", "视频文件夹", OBS_PATH_DIRECTORY, nullptr, nullptr);

	obs_property_t *order = obs_properties_add_list(props, "order_mode", "播放顺序", OBS_COMBO_TYPE_LIST,
							 OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(order, "正序（按文件名排序）", static_cast<long long>(folder_playlist::OrderMode::Forward));
	obs_property_list_add_int(order, "倒序", static_cast<long long>(folder_playlist::OrderMode::Reverse));
	obs_property_list_add_int(order, "乱序（随机打乱，一轮内不重复）",
				  static_cast<long long>(folder_playlist::OrderMode::Shuffle));

	obs_property_t *loop = obs_properties_add_list(props, "loop_mode", "循环模式", OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(loop, "无限循环（整轮播完再来一轮，乱序每轮重新打乱）", static_cast<long long>(LoopMode::ListLoop));
	obs_property_list_add_int(loop, "单曲循环（当前单个视频无限重复）", static_cast<long long>(LoopMode::SingleLoop));
	obs_property_list_add_int(loop, "不循环（只播一轮就停止）", static_cast<long long>(LoopMode::NoLoop));

	obs_properties_add_int(props, "fade_ms", "视频切换交叉淡化时长（毫秒，0=直接切）", 0, 1500, 50);
	obs_properties_add_int(props, "skip_head_sec", "跳过片头（秒）", 0, 600, 1);
	obs_properties_add_int(props, "skip_tail_sec", "跳过片尾（秒）", 0, 600, 1);
	obs_properties_add_int(props, "play_percent", "随机播放百分比（%，0=关闭；如填50=随机起点只播50%时长）", 0, 100, 5);
	obs_properties_add_text(props, "skip_pct_note", "提示：「随机播放百分比」大于 0 时，会忽略上面的跳过片头/片尾秒数。仅用于列表播放，单曲循环模式不生效。",
				OBS_TEXT_INFO);
	obs_properties_add_bool(props, "include_subfolders", "包含子文件夹");
	obs_properties_add_bool(props, "hw_decode", "硬件解码（推荐，大幅降低 CPU/软解压力）");

	obs_property_t *inactive = obs_properties_add_list(props, "inactive_mode",
							   "切出场景或隐藏（小眼睛关闭）时",
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(inactive, "停止播放并释放解码器（推荐）",
				  static_cast<long long>(InactiveMode::StopAndRelease));
	obs_property_list_add_int(inactive, "暂停播放，切回时从原位置继续",
				  static_cast<long long>(InactiveMode::PauseKeepAlive));
	obs_property_list_add_int(inactive, "继续在后台播放（旧版行为，费性能）",
				  static_cast<long long>(InactiveMode::KeepPlaying));

	size_t count = 0;
	if (data) {
		auto *s = static_cast<folder_playlist_source *>(data);
		std::lock_guard<std::mutex> lock(s->mutex);
		count = s->files.size();
	}
	char info[128];
	std::snprintf(info, sizeof(info), "当前扫描到的视频数量：%zu", count);
	obs_properties_add_text(props, "info", info, OBS_TEXT_INFO);

	obs_properties_add_button2(props, "refresh", "重新扫描文件夹", on_refresh_clicked, data);
	return props;
}

void apply_settings(folder_playlist_source *s, obs_data_t *settings)
{
	const std::string folder = obs_data_get_string(settings, "folder");
	const auto order = static_cast<folder_playlist::OrderMode>(obs_data_get_int(settings, "order_mode"));
	const bool recursive = obs_data_get_bool(settings, "include_subfolders");
	const bool hw_decode = obs_data_get_bool(settings, "hw_decode");
	const int fade_ms = std::max(0, static_cast<int>(obs_data_get_int(settings, "fade_ms")));
	const auto inactive_mode = static_cast<InactiveMode>(obs_data_get_int(settings, "inactive_mode"));

	LoopMode loop_mode = LoopMode::ListLoop;
	if (obs_data_has_user_value(settings, "loop_mode"))
		loop_mode = static_cast<LoopMode>(obs_data_get_int(settings, "loop_mode"));
	else
		loop_mode = obs_data_get_bool(settings, "loop_playlist") ? LoopMode::ListLoop : LoopMode::NoLoop;

	bool need_rebuild = false;
	bool media_settings_changed = false;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		need_rebuild = !s->initialized || folder != s->folder || order != s->order ||
			       recursive != s->include_subfolders;
		media_settings_changed = s->initialized && (hw_decode != s->hw_decode || loop_mode != s->loop_mode);
		s->folder = folder;
		s->order = order;
		s->loop_mode = loop_mode;
		s->include_subfolders = recursive;
		s->hw_decode = hw_decode;
		s->fade_ms = fade_ms;
		s->skip_head_sec = std::max(0, static_cast<int>(obs_data_get_int(settings, "skip_head_sec")));
		s->skip_tail_sec = std::max(0, static_cast<int>(obs_data_get_int(settings, "skip_tail_sec")));
		s->play_percent = std::max(0, std::min(100, static_cast<int>(obs_data_get_int(settings, "play_percent"))));
		s->inactive_mode = inactive_mode;
		s->initialized = true;
	}

	if (need_rebuild) {
		rebuild_playlist(s);
		return;
	}

	{
		std::lock_guard<std::mutex> ml(s->media_mutex);
		if (media_settings_changed && is_source_active(s) && !s->user_stopped) {
			// 参数变更直接重新起播当前项（预热的下一项也一起作废）
			if (s->next_media)
				release_child_slot(s, s->next_media);
			play_current_index(s);
		}
		sync_lifecycle_locked(s);
	}
}

void *folder_playlist_create(obs_data_t *settings, obs_source_t *source)
{
	auto *s = new folder_playlist_source();
	s->source = source;
	s->audio_thread = std::thread(audio_pump_loop, s);
	apply_settings(s, settings);
	return s;
}

void folder_playlist_destroy(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	if (!s)
		return;
	{
		std::lock_guard<std::mutex> lock(s->audio_mutex);
		s->audio_stop = true;
	}
	s->audio_cv.notify_all();
	if (s->audio_thread.joinable())
		s->audio_thread.join();

	{
		std::lock_guard<std::mutex> ml(s->media_mutex);
		release_all_children(s);
	}

	obs_enter_graphics();
	if (s->tr_a) {
		gs_texrender_destroy(s->tr_a);
		s->tr_a = nullptr;
	}
	if (s->tr_b) {
		gs_texrender_destroy(s->tr_b);
		s->tr_b = nullptr;
	}
	if (s->tr_warm) {
		gs_texrender_destroy(s->tr_warm);
		s->tr_warm = nullptr;
	}
	if (s->fade_effect) {
		gs_effect_destroy(s->fade_effect);
		s->fade_effect = nullptr;
	}
	obs_leave_graphics();
	delete s;
}

void folder_playlist_update(void *data, obs_data_t *settings)
{
	apply_settings(static_cast<folder_playlist_source *>(data), settings);
}

void folder_playlist_activate(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	sync_lifecycle_locked(s);
}

void folder_playlist_deactivate(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	sync_lifecycle_locked(s);
}

uint32_t folder_playlist_get_width(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	if (s->media) {
		uint32_t w = obs_source_get_base_width(s->media);
		if (w > 0)
			return w;
	}
	if (s->next_media)
		return obs_source_get_base_width(s->next_media);
	return 0;
}

uint32_t folder_playlist_get_height(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	if (s->media) {
		uint32_t h = obs_source_get_base_height(s->media);
		if (h > 0)
			return h;
	}
	if (s->next_media)
		return obs_source_get_base_height(s->next_media);
	return 0;
}

void folder_playlist_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	auto *s = static_cast<folder_playlist_source *>(data);

	obs_source_t *cur = nullptr;
	obs_source_t *prev = nullptr;
	obs_source_t *nxt = nullptr;
	float progress = 1.0f;
	{
		std::lock_guard<std::mutex> ml(s->media_mutex);
		cur = s->media;
		if (cur)
			obs_source_get_ref(cur);
		if (s->fade_from && s->fade_progress < 1.0f) {
			prev = s->fade_from;
			obs_source_get_ref(prev);
			progress = s->fade_progress;
		}
		if (s->next_media) {
			nxt = s->next_media;
			obs_source_get_ref(nxt);
		}
	}

	// 1) 预热离屏渲染：把新子源画进不可见纹理，强制其首帧上传 GPU 纹理
	if (nxt) {
		uint32_t nw = obs_source_get_base_width(nxt), nh = obs_source_get_base_height(nxt);
		if (!s->tr_warm)
			s->tr_warm = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		if (s->tr_warm)
			gs_texrender_reset(s->tr_warm);
		if (s->tr_warm && nw > 0 && nh > 0 && gs_texrender_begin(s->tr_warm, nw, nh)) {
			obs_source_video_render(nxt);
			gs_texrender_end(s->tr_warm);
			gs_texrender_get_texture(s->tr_warm);
			std::lock_guard<std::mutex> ml(s->media_mutex);
			if (s->next_media == nxt)
				s->next_warm_frames++;
		}
	}

	// 2) 主画面渲染（正常无淡化直接画当前源；淡化时分别进离屏再 lerp）
	if (!cur && prev) {
		obs_source_video_render(prev);
	} else if (cur) {
		if (!prev || progress >= 1.0f) {
			obs_source_video_render(cur);
		} else {
			uint32_t wa = obs_source_get_base_width(prev), ha = obs_source_get_base_height(prev);
			uint32_t wb = obs_source_get_base_width(cur), hb = obs_source_get_base_height(cur);
			if (!s->tr_a)
				s->tr_a = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
			if (!s->tr_b)
				s->tr_b = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
			if (!s->fade_effect_tried) {
				s->fade_effect_tried = true;
				char *err = nullptr;
				s->fade_effect = gs_effect_create(kCrossfadeEffectSource, "folder-playlist-crossfade.effect", &err);
				if (!s->fade_effect)
					blog(LOG_ERROR, "%s 交叉淡化 effect 编译失败: %s", kTag, err ? err : "unknown");
				if (err)
					bfree(err);
			}
			if (s->tr_a && s->tr_b && s->fade_effect && wb > 0 && hb > 0) {
				gs_texrender_reset(s->tr_a);
				gs_texrender_reset(s->tr_b);
				if (gs_texrender_begin(s->tr_a, wa, ha)) {
					obs_source_video_render(prev);
					gs_texrender_end(s->tr_a);
				}
				if (gs_texrender_begin(s->tr_b, wb, hb)) {
					obs_source_video_render(cur);
					gs_texrender_end(s->tr_b);
				}
				gs_texture_t *ta = gs_texrender_get_texture(s->tr_a);
				gs_texture_t *tb = gs_texrender_get_texture(s->tr_b);
				if (ta && tb) {
					gs_effect_set_texture(gs_effect_get_param_by_name(s->fade_effect, "image_a"), ta);
					gs_effect_set_texture(gs_effect_get_param_by_name(s->fade_effect, "image_b"), tb);
					gs_effect_set_float(gs_effect_get_param_by_name(s->fade_effect, "progress"), progress);
					const bool prev_srgb = gs_framebuffer_srgb_enabled();
					gs_enable_framebuffer_srgb(false);
					gs_blend_state_push();
					gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
					while (gs_effect_loop(s->fade_effect, "DrawCrossfade")) {
						gs_draw_sprite(nullptr, 0, wb, hb);
					}
					gs_blend_state_pop();
					gs_enable_framebuffer_srgb(prev_srgb);
				}
			} else {
				obs_source_video_render(cur);
			}
		}
	}

	// 临时 get_ref 引用在这里释放（struct 所有权引用仍在，绝不会触发析构）
	if (nxt)
		obs_source_release(nxt);
	if (prev)
		obs_source_release(prev);
	if (cur)
		obs_source_release(cur);
}

void folder_playlist_tick(void *data, float seconds)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::string promoted_name;
	size_t promoted_idx = 0, promoted_total = 0;
	bool promoted = false;
	bool finished_log = false;

	{
		std::lock_guard<std::mutex> ml(s->media_mutex);

		// 1) 生命周期同步
		sync_lifecycle_locked(s);

		int fade_ms = kDefaultFadeMs;
		{
			std::lock_guard<std::mutex> lock(s->mutex);
			fade_ms = s->fade_ms;
		}

		// 2) 推进淡化进度，完成后销毁淡出子源（旧子源早已暂停/播完，销毁无卡顿）
		if (s->fade_from && s->fade_progress < 1.0f) {
			s->fade_progress = std::min(1.0f, s->fade_progress + seconds / std::max(0.01f, fade_ms / 1000.0f));
			if (s->fade_progress >= 1.0f)
				release_child_slot(s, s->fade_from);
		}

		// 3) 预热子源就绪检查：必须 base_width>0 且已在离屏实际画出 >=2 帧
		if (s->next_media) {
			s->next_age += seconds;
			apply_entry_seek_locked(s);
			const bool tex_ready = obs_source_get_base_width(s->next_media) > 0 && s->next_warm_frames >= 2 && s->next_seek_done;
			const bool timed_out = s->next_age > kNextTimeoutSec;
			const bool allowed = (s->inactive_mode == InactiveMode::KeepPlaying || is_source_active(s));

			if (allowed && (tex_ready || timed_out)) {
				if (!tex_ready && timed_out) {
					// 预热超时未出画面：丢弃这个坏候选并跳下一个
					release_child_slot(s, s->next_media);
					step_locked(s, 1);
				} else {
					size_t ptotal = 0, pidx = 0;
					{
						std::lock_guard<std::mutex> lock(s->mutex);
						ptotal = s->files.size();
						pidx = (s->index < ptotal) ? s->index : 0;
					}
					promoted_idx = pidx + 1;
					promoted_total = ptotal;
					promoted_name = s->next_path.substr(s->next_path.find_last_of("/\\") + 1);

					// 上一轮残留的旧淡出源直接销毁
					release_child_slot(s, s->fade_from);

					// 当前 media 转淡出源，next_media 转正（引用转移，不释放新源）
					s->fade_from = s->media;
					s->media = s->next_media;
					s->next_media = nullptr;
					s->loaded_path = s->next_path;
					s->next_path.clear();
					s->next_age = 0.0f;
					s->next_warm_frames = 0;
					s->next_seek_done = false;
					s->media_stop_at_ms = s->next_stop_at_ms;
					s->next_stop_at_ms = 0;
					s->seek_settle_sec = 0.0f;
					s->since_load_sec = 0.0f;
					s->auto_paused = false;

					if (!s->fade_from || fade_ms <= 0) {
						if (s->fade_from)
							release_child_slot(s, s->fade_from);
						s->fade_progress = 1.0f;
					} else {
						// 如果旧 media 已经播完停在最后一帧就不动它；如果还在播（手动下一首/预热提前）则暂停定帧
						if (obs_source_media_get_state(s->fade_from) == OBS_MEDIA_STATE_PLAYING)
							obs_source_media_play_pause(s->fade_from, true);
						s->fade_progress = 0.0f;
					}
					s->audio_media.store(s->media, std::memory_order_release);
					promoted = true;
				}
			}
		}

		if (s->media) {
			s->since_load_sec += seconds;
			s->seek_settle_sec += seconds;
		}

		// 到达片尾跳过/随机片段的截停游标也视为播完当前段（需等 seek 生效稳定后）
		bool reached_cut = false;
		if (s->media && s->media_stop_at_ms > 0 && s->seek_settle_sec >= 0.35f) {
			const int64_t cur_ms = obs_source_media_get_time(s->media);
			if (cur_ms >= s->media_stop_at_ms)
				reached_cut = true;
		}

		// 4) ENDED 或到截停点自动切下一个（只在当前没有在预热新子源时触发）
		if (s->media && !s->next_media && !s->auto_paused &&
		    (s->inactive_mode == InactiveMode::KeepPlaying || is_source_active(s)) &&
		    (obs_source_media_get_state(s->media) == OBS_MEDIA_STATE_ENDED || reached_cut) &&
		    s->since_load_sec >= kOpenGraceSeconds) {
			LoopMode loop_mode;
			{
				std::lock_guard<std::mutex> lock(s->mutex);
				loop_mode = s->loop_mode;
			}
			if (loop_mode == LoopMode::SingleLoop) {
				play_current_index(s);
			} else {
				bool just_finished = false;
				{
					std::lock_guard<std::mutex> lock(s->mutex);
					const size_t total = s->files.size();
					if (!s->finished && total > 0) {
						if (s->index + 1 < total) {
							s->index++;
						} else if (loop_mode == LoopMode::ListLoop) {
							if (s->order == folder_playlist::OrderMode::Shuffle && total > 1)
								folder_playlist::reshuffle_next_round(s->files);
							s->index = 0;
						} else {
							s->finished = true;
							just_finished = true;
						}
					}
				}
				finished_log = just_finished;
				if (!just_finished)
					play_current_index(s);
			}
		}
	}

	if (finished_log)
		blog(LOG_INFO, "%s 播放列表播放完毕（不循环模式，停在最后一帧）", kTag);
	if (promoted) {
		clear_audio_queue(s);
		blog(LOG_INFO, "%s 正在播放 (%zu/%zu)：%s", kTag, promoted_idx, promoted_total, promoted_name.c_str());
	}
}

// ---- 媒体控制 ----

void folder_playlist_media_play_pause(void *data, bool pause)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	if (pause) {
		s->auto_paused = false;
		if (s->media)
			obs_source_media_play_pause(s->media, true);
		return;
	}
	s->auto_paused = false;
	s->user_stopped = false;
	if (!s->media) {
		play_current_index(s);
		return;
	}
	const enum obs_media_state st = obs_source_media_get_state(s->media);
	if (st == OBS_MEDIA_STATE_ENDED || st == OBS_MEDIA_STATE_STOPPED) {
		bool finished = false;
		{
			std::lock_guard<std::mutex> lock(s->mutex);
			finished = s->finished;
		}
		if (finished)
			restart_playlist_locked(s);
		else
			play_current_index(s);
		return;
	}
	obs_source_media_play_pause(s->media, false);
}

void folder_playlist_media_restart(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	bool finished = false;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		finished = s->finished;
	}
	if (finished)
		restart_playlist_locked(s);
	else
		play_current_index(s);
}

void folder_playlist_media_stop(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	s->auto_paused = false;
	s->user_stopped = true;
	release_all_children(s);
	clear_audio_queue(s);
}

void folder_playlist_media_next(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	step_locked(s, 1);
}

void folder_playlist_media_previous(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	step_locked(s, -1);
}

int64_t folder_playlist_media_get_duration(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	return s->media ? obs_source_media_get_duration(s->media) : 0;
}

int64_t folder_playlist_media_get_time(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	return s->media ? obs_source_media_get_time(s->media) : 0;
}

void folder_playlist_media_set_time(void *data, int64_t ms)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	if (s->media)
		obs_source_media_set_time(s->media, ms);
}

enum obs_media_state folder_playlist_media_get_state(void *data)
{
	auto *s = static_cast<folder_playlist_source *>(data);
	std::lock_guard<std::mutex> ml(s->media_mutex);
	return s->media ? obs_source_media_get_state(s->media) : OBS_MEDIA_STATE_NONE;
}

} // namespace

void register_folder_playlist_source(void)
{
	obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			    OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.get_name = folder_playlist_get_name;
	info.create = folder_playlist_create;
	info.destroy = folder_playlist_destroy;
	info.get_defaults = folder_playlist_get_defaults;
	info.get_properties = folder_playlist_get_properties;
	info.update = folder_playlist_update;
	info.activate = folder_playlist_activate;
	info.deactivate = folder_playlist_deactivate;
	info.get_width = folder_playlist_get_width;
	info.get_height = folder_playlist_get_height;
	info.video_tick = folder_playlist_tick;
	info.video_render = folder_playlist_video_render;
	info.icon_type = OBS_ICON_TYPE_MEDIA;
	info.media_play_pause = folder_playlist_media_play_pause;
	info.media_restart = folder_playlist_media_restart;
	info.media_stop = folder_playlist_media_stop;
	info.media_next = folder_playlist_media_next;
	info.media_previous = folder_playlist_media_previous;
	info.media_get_duration = folder_playlist_media_get_duration;
	info.media_get_time = folder_playlist_media_get_time;
	info.media_set_time = folder_playlist_media_set_time;
	info.media_get_state = folder_playlist_media_get_state;

	obs_register_source(&info);
}
