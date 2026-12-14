#pragma once

#define PLUGIN_NAME "obs-ram-react"
#define PLUGIN_DISPLAY_NAME "React Video Loader"
#define PLUGIN_VERSION "0.1.0"

#ifdef OBS_RAM_REACT_PLUGIN
#include <obs-module.h>
#define ram_log(level, format, ...) \
	blog(level, "[" PLUGIN_NAME "] " format, ##__VA_ARGS__)
#else
#include <cstdio>
#define LOG_ERROR 100
#define LOG_WARNING 200
#define LOG_INFO 300
#define LOG_DEBUG 400
#define ram_log(level, format, ...) \
	do { \
		std::fprintf(stderr, "[" PLUGIN_NAME "] " format "\n", ##__VA_ARGS__); \
	} while (0)
#endif
