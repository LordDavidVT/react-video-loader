#include "plugin-support.h"
#include "context-bar-patcher.hpp"
#include "ram-source.hpp"
#include "react-dock.hpp"
#include "react-manager.hpp"

#include <QPointer>

#include <obs-frontend-api.h>
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

namespace {

ramreact::ReactManager *g_manager = nullptr;
QPointer<ramreact::ReactDock> g_dock;

} // namespace

MODULE_EXPORT const char *obs_module_name(void)
{
	return PLUGIN_DISPLAY_NAME;
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Download YouTube and web videos straight into RAM with yt-dlp and play them natively in OBS.";
}

bool obs_module_load(void)
{
	ram_log(LOG_INFO, "Loading %s v%s", PLUGIN_DISPLAY_NAME, PLUGIN_VERSION);

	ramreact::RamReactSource::register_source();

	g_manager = new ramreact::ReactManager(nullptr);
	g_manager->initialize();

	auto *main_win = static_cast<QWidget *>(obs_frontend_get_main_window());
	if (main_win) {
		new ramreact::ContextBarPatcher(g_manager, main_win, g_manager);

		g_dock = new ramreact::ReactDock(g_manager, main_win);
		const char *dock_title = obs_module_text("RamReact.DockTitle");
		if (!dock_title || !*dock_title)
			dock_title = PLUGIN_DISPLAY_NAME;

		if (!obs_frontend_add_dock_by_id("obs_ram_react_dock", dock_title, g_dock.data())) {
			ram_log(LOG_WARNING, "Failed to register OBS dock 'obs_ram_react_dock'");
			delete g_dock.data();
			g_dock = nullptr;
		}
	}

	ram_log(LOG_INFO, "%s loaded successfully", PLUGIN_DISPLAY_NAME);
	return true;
}

void obs_module_unload(void)
{
	ram_log(LOG_INFO, "Unloading %s", PLUGIN_DISPLAY_NAME);
	if (g_manager) {
		g_manager->shutdown();
		delete g_manager;
		g_manager = nullptr;
	}
	g_dock = nullptr;
}
