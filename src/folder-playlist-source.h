#pragma once

// 注册本插件的 OBS 源。以后加新功能时，在这里声明新的注册函数，
// 并在 plugin-main.cpp 的 obs_module_load 里调用。
void register_folder_playlist_source(void);
