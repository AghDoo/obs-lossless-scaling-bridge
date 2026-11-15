#include "ls-filter.hpp"
#include "obs-minimal.h"

namespace {

obs_module_t *g_module_pointer = nullptr;
lookup_t *g_locale_lookup = nullptr;

} // namespace

#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

PLUGIN_EXPORT void obs_module_set_pointer(obs_module_t *module) {
	g_module_pointer = module;
}

PLUGIN_EXPORT uint32_t obs_module_ver(void) {
	return OBS_API_VERSION_33_0_1;
}

PLUGIN_EXPORT const char *obs_module_description(void) {
	return "Headless Lossless Scaling Bridge (LSFG 3.1 Frame Generation + Upscaling) Effect Filter";
}

PLUGIN_EXPORT void obs_module_set_locale(const char *locale) {
	if (g_locale_lookup) {
		text_lookup_destroy(g_locale_lookup);
		g_locale_lookup = nullptr;
	}
	if (g_module_pointer && locale) {
		g_locale_lookup = obs_module_load_locale(g_module_pointer, "en-US", locale);
	}
}

PLUGIN_EXPORT void obs_module_free_locale(void) {
	if (g_locale_lookup) {
		text_lookup_destroy(g_locale_lookup);
		g_locale_lookup = nullptr;
	}
}

PLUGIN_EXPORT bool obs_module_get_string(const char *lookup_val, const char **out) {
	if (!g_locale_lookup || !lookup_val || !out) return false;
	return text_lookup_getstr(g_locale_lookup, lookup_val, out);
}

extern "C" const char *obs_module_text(const char *lookup_string) {
	const char *out = lookup_string;
	if (obs_module_get_string(lookup_string, &out) && out) {
		return out;
	}
	return lookup_string;
}

PLUGIN_EXPORT bool obs_module_load(void) {
	register_lossless_scaling_filter();
	blog(LOG_INFO, "[obs-lossless-scaling-bridge] Loaded plugin (LSFG 3.1 + Scaling filters registered)");
	return true;
}

PLUGIN_EXPORT void obs_module_unload(void) {
	obs_module_free_locale();
	blog(LOG_INFO, "[obs-lossless-scaling-bridge] Unloaded plugin");
}
