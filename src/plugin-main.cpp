#include "folder-playlist-source.h"

#include <obs-module.h>

OBS_DECLARE_MODULE()

#define PLUGIN_VERSION "0.4.1"

bool obs_module_load(void)
{
	register_folder_playlist_source();
	blog(LOG_INFO, "[folder-playlist] 插件已加载 (v" PLUGIN_VERSION ")");
	return true;
}

/* 这个宏在 obs-module.h 里没有强制要求，但带上方便 OBS 日志里显示模块名 */
MODULE_EXPORT const char *obs_module_name(void)
{
	return "Folder Playlist (文件夹视频播放列表)";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "文件夹视频播放列表：把文件夹里的视频按正序/倒序/乱序依次播放";
}

MODULE_EXPORT void obs_module_unload(void)
{
	blog(LOG_INFO, "[folder-playlist] 插件已卸载");
}
