#include "ls-filter.hpp"

#include "lsfg-bridge.hpp"
#include "obs-minimal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <d3d11.h>
#include <mutex>
#include <string>

namespace {

constexpr const char *kFilterId = "lossless_scaling_bridge_filter";
constexpr const char *kDefaultDllPath =
    "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll";

const std::string &GetDefaultDllPath() {
	static const std::string resolved = []() -> std::string {
		const char drives[] = {'C', 'D', 'E', 'F'};
		const char *suffixes[] = {
		    ":\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll",
		    ":\\SteamLibrary\\steamapps\\common\\Lossless Scaling\\Lossless.dll",
		};
		for (char d : drives) {
			for (const char *suf : suffixes) {
				std::string candidate(1, d);
				candidate += suf;
				const DWORD attrs = GetFileAttributesA(candidate.c_str());
				if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
					return candidate;
				}
			}
		}
		return kDefaultDllPath;
	}();
	return resolved;
}

constexpr const char *kPropDllPath = "dll_path";
constexpr const char *kPropComputeGpu = "compute_gpu";
constexpr const char *kPropFgGroup = "fg_group";
constexpr const char *kPropFgEnabled = "fg_enabled";
constexpr const char *kPropCadenceMode = "cadence_mode";
constexpr const char *kPropFgMultiplier = "fg_multiplier";
constexpr const char *kPropTargetFpsMode = "target_fps_mode";
constexpr const char *kPropTargetFps = "target_fps";
constexpr const char *kPropSourceFps = "source_fps";
constexpr const char *kPropFlowScale = "fg_flow_scale";
constexpr const char *kPropFgPerf = "fg_perf_mode";
constexpr const char *kPropTolerance = "timestamp_tolerance";

constexpr const char *kPropScaleGroup = "scaling_group";
constexpr const char *kPropScalingType = "scaling_type";
constexpr const char *kPropScaleFactor = "scale_factor";
constexpr const char *kPropSharpness = "sharpness";
constexpr const char *kPropLs1Perf = "ls1_perf";
constexpr const char *kPropFsrOpt = "fsr_optimized";
constexpr const char *kPropAnime4kSize = "anime4k_size";
constexpr const char *kPropAnime4kVrs = "anime4k_vrs";
constexpr const char *kPropStatusInfo = "status_info";

std::wstring Utf8ToWide(const char *str) {
	if (!str || !*str) return L"";
	const int needed = MultiByteToWideChar(CP_UTF8, 0, str, -1, nullptr, 0);
	if (needed <= 1) return L"";
	std::wstring out(static_cast<size_t>(needed - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, str, -1, out.data(), needed);
	return out;
}

uint32_t ComputeScaledDim(uint32_t in_dim, const lsfg::Config &cfg) {
	if (in_dim == 0 || cfg.scaling_type == lsfg::ScalingType::Off) return in_dim;
	const float factor = std::clamp(cfg.scale_factor, 1.0f, 4.0f);
	return std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(in_dim) * factor)));
}

bool ConfigsRequireRebuild(const lsfg::Config &a, const lsfg::Config &b) {
	return a.dll_path != b.dll_path ||
	       a.compute_gpu_id != b.compute_gpu_id ||
	       a.fg_enabled != b.fg_enabled ||
	       a.fg_flow_scale != b.fg_flow_scale ||
	       a.fg_perf_mode != b.fg_perf_mode ||
	       a.scaling_type != b.scaling_type ||
	       a.scaling_subtype != b.scaling_subtype ||
	       std::abs(a.scale_factor - b.scale_factor) >= 1e-4f ||
	       a.sharpness != b.sharpness ||
	       a.anime4k_vrs != b.anime4k_vrs;
}

bool ConfigsEqual(const lsfg::Config &a, const lsfg::Config &b) {
	return a.dll_path == b.dll_path &&
	       a.compute_gpu_id == b.compute_gpu_id &&
	       a.fg_enabled == b.fg_enabled &&
	       a.cadence_mode == b.cadence_mode &&
	       std::abs(a.source_fps - b.source_fps) < 1e-4 &&
	       std::abs(a.target_fps - b.target_fps) < 1e-4 &&
	       a.fg_multiplier == b.fg_multiplier &&
	       a.fg_flow_scale == b.fg_flow_scale &&
	       a.fg_perf_mode == b.fg_perf_mode &&
	       std::abs(a.timestamp_tolerance - b.timestamp_tolerance) < 1e-4f &&
	       a.scaling_type == b.scaling_type &&
	       a.scaling_subtype == b.scaling_subtype &&
	       std::abs(a.scale_factor - b.scale_factor) < 1e-4f &&
	       a.sharpness == b.sharpness &&
	       a.anime4k_vrs == b.anime4k_vrs;
}

lsfg::Config ParseSettings(obs_data_t *settings) {
	lsfg::Config cfg{};
	const char *path = obs_data_get_string(settings, kPropDllPath);
	cfg.dll_path = (path && *path) ? Utf8ToWide(path) : Utf8ToWide(GetDefaultDllPath().c_str());
	const char *gpu_id = obs_data_get_string(settings, kPropComputeGpu);
	cfg.compute_gpu_id = (gpu_id && *gpu_id) ? gpu_id : "auto";
	cfg.fg_enabled = obs_data_get_bool(settings, kPropFgEnabled);
	cfg.cadence_mode = (obs_data_get_int(settings, kPropCadenceMode) == 1)
	                       ? lsfg::CadenceMode::AdaptiveTimestamp
	                       : lsfg::CadenceMode::FixedCadence;
	cfg.source_fps = std::clamp(obs_data_get_double(settings, kPropSourceFps), 1.0, 240.0);
	cfg.fg_multiplier = std::clamp(static_cast<int32_t>(obs_data_get_int(settings, kPropFgMultiplier)), 2, 20);
	const long long target_mode = obs_data_get_int(settings, kPropTargetFpsMode);
	if (target_mode == 0) {
		cfg.target_fps = 0.0;
	} else if (target_mode > 0) {
		cfg.target_fps = std::clamp(static_cast<double>(target_mode), 1.0, 240.0);
	} else {
		cfg.target_fps = std::clamp(static_cast<double>(obs_data_get_int(settings, kPropTargetFps)), 10.0, 240.0);
	}
	cfg.fg_flow_scale = std::clamp(static_cast<int32_t>(obs_data_get_int(settings, kPropFlowScale)), 25, 100);
	cfg.fg_perf_mode = obs_data_get_bool(settings, kPropFgPerf);
	cfg.timestamp_tolerance =
	    std::clamp(static_cast<float>(obs_data_get_double(settings, kPropTolerance)), 0.01f, 0.50f);

	const int st = std::clamp(static_cast<int>(obs_data_get_int(settings, kPropScalingType)), 0, 10);
	cfg.scaling_type = static_cast<lsfg::ScalingType>(st);
	cfg.scale_factor = std::clamp(static_cast<float>(obs_data_get_double(settings, kPropScaleFactor)), 1.0f, 4.0f);
	cfg.sharpness = std::clamp(static_cast<int32_t>(obs_data_get_int(settings, kPropSharpness)), 1, 10);
	cfg.anime4k_vrs = obs_data_get_bool(settings, kPropAnime4kVrs);

	switch (cfg.scaling_type) {
	case lsfg::ScalingType::LS1:
		cfg.scaling_subtype = obs_data_get_bool(settings, kPropLs1Perf) ? 1 : 0;
		break;
	case lsfg::ScalingType::FSR:
		cfg.scaling_subtype = obs_data_get_bool(settings, kPropFsrOpt) ? 1 : 0;
		break;
	case lsfg::ScalingType::Anime4K:
		cfg.scaling_subtype =
		    std::clamp(static_cast<int32_t>(obs_data_get_int(settings, kPropAnime4kSize)), 0, 4);
		break;
	default:
		cfg.scaling_subtype = 0;
		break;
	}
	return cfg;
}

struct FilterData {
	obs_source_t *source = nullptr;

	std::mutex state_mutex;
	lsfg::Config pending_cfg{};
	bool dirty_config = true;
	std::string status_text = "Initializing...";
	uint64_t obs_gpu_luid = 0;
	std::string obs_gpu_name;

	// Owned on the OBS graphics thread only
	lsfg::Config active_cfg{};
	lsfg::Bridge bridge{};
	ID3D11Device *d3d_device = nullptr;
	ID3D11DeviceContext *d3d_ctx = nullptr;
	gs_texrender_t *texrender = nullptr;
	gs_texture_t *out_gs_tex = nullptr;
	uint32_t out_tex_w = 0;
	uint32_t out_tex_h = 0;
	uint32_t configured_in_w = 0;
	uint32_t configured_in_h = 0;
	bool config_failed = false;
	std::string logged_error;

	float last_dt = 1.0f / 30.0f;
	uint64_t rendered_frames = 0;
	bool processed_frame = false;
};

void UpdateStatus(FilterData *f, const std::string &msg) {
	std::lock_guard<std::mutex> lock(f->state_mutex);
	f->status_text = msg;
}

bool OnPropertiesModified(obs_properties_t *props, obs_property_t *, obs_data_t *settings) {
	const bool fg_on = obs_data_get_bool(settings, kPropFgEnabled);
	const bool adaptive = (obs_data_get_int(settings, kPropCadenceMode) == 1);
	const long long target_mode = obs_data_get_int(settings, kPropTargetFpsMode);
	const int st = static_cast<int>(obs_data_get_int(settings, kPropScalingType));
	const auto scaling = static_cast<lsfg::ScalingType>(std::clamp(st, 0, 10));

	if (auto *p = obs_properties_get(props, kPropCadenceMode)) obs_property_set_visible(p, fg_on);
	if (auto *p = obs_properties_get(props, kPropFgMultiplier)) obs_property_set_visible(p, fg_on && !adaptive);
	if (auto *p = obs_properties_get(props, kPropTargetFpsMode)) obs_property_set_visible(p, fg_on && adaptive);
	if (auto *p = obs_properties_get(props, kPropTargetFps)) {
		obs_property_set_visible(p, fg_on && adaptive && (target_mode < 0));
	}
	if (auto *p = obs_properties_get(props, kPropSourceFps)) obs_property_set_visible(p, false);
	if (auto *p = obs_properties_get(props, kPropFlowScale)) obs_property_set_visible(p, fg_on);
	if (auto *p = obs_properties_get(props, kPropFgPerf)) obs_property_set_visible(p, fg_on);
	if (auto *p = obs_properties_get(props, kPropTolerance)) obs_property_set_visible(p, fg_on && adaptive);

	const bool scaling_on = (scaling != lsfg::ScalingType::Off);
	const bool has_sharpness = (scaling == lsfg::ScalingType::LS1 ||
	                            scaling == lsfg::ScalingType::FSR ||
	                            scaling == lsfg::ScalingType::NIS ||
	                            scaling == lsfg::ScalingType::BicubicCAS);

	if (auto *p = obs_properties_get(props, kPropScaleFactor)) obs_property_set_visible(p, scaling_on);
	if (auto *p = obs_properties_get(props, kPropSharpness)) obs_property_set_visible(p, has_sharpness);
	if (auto *p = obs_properties_get(props, kPropLs1Perf)) {
		obs_property_set_visible(p, scaling == lsfg::ScalingType::LS1);
	}
	if (auto *p = obs_properties_get(props, kPropFsrOpt)) {
		obs_property_set_visible(p, scaling == lsfg::ScalingType::FSR);
	}
	if (auto *p = obs_properties_get(props, kPropAnime4kSize)) {
		obs_property_set_visible(p, scaling == lsfg::ScalingType::Anime4K);
	}
	if (auto *p = obs_properties_get(props, kPropAnime4kVrs)) {
		obs_property_set_visible(p, scaling == lsfg::ScalingType::Anime4K);
	}

	return true;
}

const char *FilterGetName(void *) {
	return obs_module_text("LosslessScalingFilter");
}

void FilterGetDefaults(obs_data_t *settings) {
	obs_data_set_default_string(settings, kPropDllPath, GetDefaultDllPath().c_str());
	obs_data_set_default_string(settings, kPropComputeGpu, "auto");
	obs_data_set_default_bool(settings, kPropFgEnabled, true);
	obs_data_set_default_int(settings, kPropCadenceMode, 1);
	obs_data_set_default_int(settings, kPropFgMultiplier, 2);
	obs_data_set_default_int(settings, kPropTargetFpsMode, 0);
	obs_data_set_default_int(settings, kPropTargetFps, 60);
	obs_data_set_default_double(settings, kPropSourceFps, 23.976);
	obs_data_set_default_int(settings, kPropFlowScale, 100);
	obs_data_set_default_bool(settings, kPropFgPerf, false);
	obs_data_set_default_double(settings, kPropTolerance, 0.05);

	obs_data_set_default_int(settings, kPropScalingType, 0);
	obs_data_set_default_double(settings, kPropScaleFactor, 1.0);
	obs_data_set_default_int(settings, kPropSharpness, 3);
	obs_data_set_default_bool(settings, kPropLs1Perf, false);
	obs_data_set_default_bool(settings, kPropFsrOpt, true);
	obs_data_set_default_int(settings, kPropAnime4kSize, 2); // Large
	obs_data_set_default_bool(settings, kPropAnime4kVrs, false);
}

void FilterUpdate(void *data, obs_data_t *settings) {
	auto *f = static_cast<FilterData *>(data);
	lsfg::Config next = ParseSettings(settings);

	std::lock_guard<std::mutex> lock(f->state_mutex);
	f->pending_cfg = next;
	f->dirty_config = true;
}

void *FilterCreate(obs_data_t *settings, obs_source_t *source) {
	auto *f = new FilterData();
	f->source = source;
	FilterUpdate(f, settings);
	return f;
}

void FilterDestroy(void *data) {
	auto *f = static_cast<FilterData *>(data);
	obs_enter_graphics();
	f->bridge.Shutdown();
	if (f->d3d_ctx) {
		f->d3d_ctx->Release();
		f->d3d_ctx = nullptr;
	}
	f->d3d_device = nullptr;
	if (f->out_gs_tex) {
		gs_texture_destroy(f->out_gs_tex);
		f->out_gs_tex = nullptr;
	}
	if (f->texrender) {
		gs_texrender_destroy(f->texrender);
		f->texrender = nullptr;
	}
	obs_leave_graphics();
	delete f;
}

uint32_t FilterGetWidth(void *data) {
	auto *f = static_cast<FilterData *>(data);
	obs_source_t *target = obs_filter_get_target(f->source);
	if (!target) return 0;
	const uint32_t in_w = obs_source_get_base_width(target);
	std::lock_guard<std::mutex> lock(f->state_mutex);
	return ComputeScaledDim(in_w, f->pending_cfg);
}

uint32_t FilterGetHeight(void *data) {
	auto *f = static_cast<FilterData *>(data);
	obs_source_t *target = obs_filter_get_target(f->source);
	if (!target) return 0;
	const uint32_t in_h = obs_source_get_base_height(target);
	std::lock_guard<std::mutex> lock(f->state_mutex);
	return ComputeScaledDim(in_h, f->pending_cfg);
}

obs_properties_t *FilterGetProperties(void *data) {
	auto *f = static_cast<FilterData *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_properties_add_path(props, kPropDllPath, obs_module_text("LosslessDllPath"), OBS_PATH_FILE,
	                        "Lossless.dll (Lossless.dll);;DLL Files (*.dll)",
	                        GetDefaultDllPath().c_str());

	uint64_t obs_luid = 0;
	std::string obs_name;
	std::string saved_gpu_id = "auto";
	if (f) {
		std::lock_guard<std::mutex> lock(f->state_mutex);
		obs_luid = f->obs_gpu_luid;
		obs_name = f->obs_gpu_name;
		if (!f->pending_cfg.compute_gpu_id.empty()) {
			saved_gpu_id = f->pending_cfg.compute_gpu_id;
		}
	}

	obs_property_t *gpu_list = obs_properties_add_list(props, kPropComputeGpu, obs_module_text("ComputeGpu"),
	                                                   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(gpu_list, obs_module_text("ComputeGpuDesc"));
	if (!obs_name.empty()) {
		char auto_label[256];
		std::snprintf(auto_label, sizeof(auto_label), "%s [%s]", obs_module_text("ComputeGpuAuto"), obs_name.c_str());
		obs_property_list_add_string(gpu_list, auto_label, "auto");
	} else {
		obs_property_list_add_string(gpu_list, obs_module_text("ComputeGpuAuto"), "auto");
	}

	bool found_saved_gpu = (saved_gpu_id == "auto");
	for (const auto &gpu : lsfg::EnumerateHardwareGpus()) {
		const double vram_gb = static_cast<double>(gpu.vram_bytes) / (1024.0 * 1024.0 * 1024.0);
		const bool is_obs = (obs_luid != 0 && gpu.luid == obs_luid);
		char label[256];
		if (vram_gb >= 0.1) {
			std::snprintf(label, sizeof(label), "%s (%.1f GB)%s",
			              gpu.name.c_str(), vram_gb, is_obs ? " [OBS]" : "");
		} else {
			std::snprintf(label, sizeof(label), "%s%s",
			              gpu.name.c_str(), is_obs ? " [OBS]" : "");
		}
		obs_property_list_add_string(gpu_list, label, gpu.id.c_str());
		if (gpu.id == saved_gpu_id) {
			found_saved_gpu = true;
		}
	}
	if (!found_saved_gpu) {
		char missing_label[256];
		std::snprintf(missing_label, sizeof(missing_label), "%s (Not found)", saved_gpu_id.c_str());
		obs_property_list_add_string(gpu_list, missing_label, saved_gpu_id.c_str());
	}

	// Frame Generation group
	obs_properties_t *fg_props = obs_properties_create();
	obs_property_t *fg_en = obs_properties_add_bool(fg_props, kPropFgEnabled, obs_module_text("FgEnabled"));
	obs_property_set_modified_callback(fg_en, OnPropertiesModified);

	obs_property_t *cadence = obs_properties_add_list(fg_props, kPropCadenceMode, obs_module_text("CadenceMode"),
	                                                  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(cadence, obs_module_text("CadenceAdaptive"), 1);
	obs_property_list_add_int(cadence, obs_module_text("CadenceFixed"), 0);
	obs_property_set_modified_callback(cadence, OnPropertiesModified);

	obs_properties_add_int_slider(fg_props, kPropFgMultiplier, obs_module_text("FgMultiplier"), 2, 20, 1);

	obs_property_t *target_mode = obs_properties_add_list(fg_props, kPropTargetFpsMode,
	                                                      obs_module_text("TargetFpsMode"),
	                                                      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(target_mode, obs_module_text("TargetFollowObs"), 0);
	obs_property_list_add_int(target_mode, obs_module_text("Target30Fps"), 30);
	obs_property_list_add_int(target_mode, obs_module_text("Target60Fps"), 60);
	obs_property_list_add_int(target_mode, obs_module_text("TargetCustomFps"), -1);
	obs_property_set_modified_callback(target_mode, OnPropertiesModified);

	obs_properties_add_int_slider(fg_props, kPropTargetFps, obs_module_text("TargetFpsCustomValue"), 10, 240, 1);

	obs_property_t *src_fps = obs_properties_add_float_slider(
	    fg_props, kPropSourceFps, obs_module_text("SourceFps"), 10.0, 120.0, 0.001);
	obs_property_set_long_description(src_fps, obs_module_text("SourceFpsDesc"));

	obs_properties_add_int_slider(fg_props, kPropFlowScale, obs_module_text("FlowScale"), 25, 100, 5);
	obs_properties_add_bool(fg_props, kPropFgPerf, obs_module_text("FgPerfMode"));
	obs_properties_add_float_slider(fg_props, kPropTolerance, obs_module_text("TimestampTolerance"),
	                                0.01, 0.25, 0.01);

	obs_properties_add_group(props, kPropFgGroup, obs_module_text("FgGroup"), OBS_GROUP_NORMAL, fg_props);

	// Scaling group
	obs_properties_t *sc_props = obs_properties_create();
	obs_property_t *sc_type = obs_properties_add_list(sc_props, kPropScalingType, obs_module_text("ScalingType"),
	                                                  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(sc_type, obs_module_text("ScalingOff"), 0);
	obs_property_list_add_int(sc_type, "LS1", 1);
	obs_property_list_add_int(sc_type, "AMD FSR", 2);
	obs_property_list_add_int(sc_type, "NVIDIA Image Scaling (NIS)", 3);
	obs_property_list_add_int(sc_type, "SGSR", 4);
	obs_property_list_add_int(sc_type, "Bicubic CAS", 5);
	obs_property_list_add_int(sc_type, "Anime4K", 6);
	obs_property_list_add_int(sc_type, "xBR", 7);
	obs_property_list_add_int(sc_type, "Sharp Bilinear", 8);
	obs_property_list_add_int(sc_type, "Integer", 9);
	obs_property_list_add_int(sc_type, "Nearest", 10);
	obs_property_set_modified_callback(sc_type, OnPropertiesModified);

	obs_property_t *scale_factor = obs_properties_add_float_slider(
	    sc_props, kPropScaleFactor, obs_module_text("ScaleFactor"), 1.0, 4.0, 0.05);
	obs_property_set_long_description(scale_factor, obs_module_text("ScaleFactorDesc"));

	obs_properties_add_int_slider(sc_props, kPropSharpness, obs_module_text("Sharpness"), 1, 10, 1);
	obs_properties_add_bool(sc_props, kPropLs1Perf, obs_module_text("Ls1PerfMode"));
	obs_properties_add_bool(sc_props, kPropFsrOpt, obs_module_text("FsrOptimized"));

	obs_property_t *a4k_size = obs_properties_add_list(sc_props, kPropAnime4kSize, obs_module_text("Anime4kSize"),
	                                                   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(a4k_size, "Small (S)", 0);
	obs_property_list_add_int(a4k_size, "Medium (M)", 1);
	obs_property_list_add_int(a4k_size, "Large (L)", 2);
	obs_property_list_add_int(a4k_size, "Very Large (VL)", 3);
	obs_property_list_add_int(a4k_size, "Ultra Large (UL)", 4);

	obs_properties_add_bool(sc_props, kPropAnime4kVrs, obs_module_text("Anime4kVrs"));

	obs_properties_add_group(props, kPropScaleGroup, obs_module_text("ScalingGroup"), OBS_GROUP_NORMAL, sc_props);

	std::string status_copy;
	if (f) {
		std::lock_guard<std::mutex> lock(f->state_mutex);
		status_copy = f->status_text;
	}
	obs_properties_add_text(props, kPropStatusInfo,
	                        status_copy.empty() ? obs_module_text("StatusReady") : status_copy.c_str(),
	                        OBS_TEXT_INFO);

	if (f && f->source) {
		obs_data_t *cur = obs_source_get_settings(f->source);
		if (cur) {
			OnPropertiesModified(props, nullptr, cur);
			obs_data_release(cur);
		}
	}

	return props;
}

void FilterVideoTick(void *data, float seconds) {
	auto *f = static_cast<FilterData *>(data);
	if (seconds > 0.0f && seconds < 1.0f) {
		f->last_dt = seconds;
	}
	f->processed_frame = false;
}

void FilterVideoRender(void *data, gs_effect_t *) {
	auto *f = static_cast<FilterData *>(data);
	obs_source_t *target = obs_filter_get_target(f->source);
	obs_source_t *parent = obs_filter_get_parent(f->source);
	if (!target || !parent) {
		obs_source_skip_video_filter(f->source);
		return;
	}

	const uint32_t cx = obs_source_get_base_width(target);
	const uint32_t cy = obs_source_get_base_height(target);
	if (cx == 0 || cy == 0) {
		obs_source_skip_video_filter(f->source);
		return;
	}

	lsfg::Config next_cfg{};
	bool need_rebuild = false;
	bool need_dynamic = false;
	{
		std::lock_guard<std::mutex> lock(f->state_mutex);
		if (f->dirty_config) {
			next_cfg = f->pending_cfg;
			f->dirty_config = false;
			if (ConfigsRequireRebuild(next_cfg, f->active_cfg) || f->config_failed) {
				need_rebuild = true;
			} else if (!ConfigsEqual(next_cfg, f->active_cfg)) {
				need_dynamic = true;
			}
		} else {
			next_cfg = f->active_cfg;
		}
	}

	if (!next_cfg.fg_enabled && next_cfg.scaling_type == lsfg::ScalingType::Off) {
		if (need_rebuild || need_dynamic) {
			f->bridge.Shutdown();
			f->active_cfg = next_cfg;
			f->config_failed = false;
			f->processed_frame = false;
			UpdateStatus(f, "Bypassed (Frame Generation and Scaling are both Off)");
		}
		obs_source_skip_video_filter(f->source);
		return;
	}

	auto *dev = reinterpret_cast<ID3D11Device *>(gs_get_device_obj());
	if (!dev) {
		UpdateStatus(f, "Error: OBS active renderer is not Direct3D 11");
		obs_source_skip_video_filter(f->source);
		return;
	}
	if (dev != f->d3d_device) {
		if (f->d3d_ctx) {
			f->d3d_ctx->Release();
			f->d3d_ctx = nullptr;
		}
		f->d3d_device = dev;
		dev->GetImmediateContext(&f->d3d_ctx);
		lsfg::GpuAdapterInfo obs_info{};
		if (lsfg::QueryDeviceAdapterInfo(dev, obs_info)) {
			std::lock_guard<std::mutex> lock(f->state_mutex);
			f->obs_gpu_luid = obs_info.luid;
			f->obs_gpu_name = obs_info.name;
		}
		need_rebuild = true;
	}
	if (!f->d3d_ctx) {
		UpdateStatus(f, "Error: Failed to acquire D3D11 immediate context");
		obs_source_skip_video_filter(f->source);
		return;
	}

	if (need_rebuild || !f->bridge.IsReady() || f->configured_in_w != cx || f->configured_in_h != cy) {
		if (f->config_failed && !need_rebuild && f->configured_in_w == cx && f->configured_in_h == cy) {
			obs_source_skip_video_filter(f->source);
			return;
		}
		f->active_cfg = next_cfg;
		f->configured_in_w = cx;
		f->configured_in_h = cy;
		if (!f->bridge.Configure(f->d3d_device, f->d3d_ctx, cx, cy, f->active_cfg)) {
			f->config_failed = true;
			const std::string &err = f->bridge.LastError();
			UpdateStatus(f, "Error: " + err);
			if (err != f->logged_error) {
				f->logged_error = err;
				blog(LOG_ERROR, "[obs-lossless-scaling-bridge] %s", err.c_str());
			}
			obs_source_skip_video_filter(f->source);
			return;
		}
		f->config_failed = false;
		f->logged_error.clear();
		f->rendered_frames = 0;
		f->processed_frame = false;

		char status_buf[320];
		std::snprintf(status_buf, sizeof(status_buf),
		              "Active (%ux%u -> %ux%u | GPU: %s [%s%s] | FG=%s | Scale=%dx)",
		              cx, cy, f->bridge.OutputWidth(), f->bridge.OutputHeight(),
		              f->bridge.ActiveGpuName().c_str(),
		              lsfg::TransferModeName(f->bridge.ActiveTransferMode()),
		              f->bridge.IsAsyncPipelineActive() ? " Async" : "",
		              f->active_cfg.fg_enabled ? "LSFG 3.1" : "Off",
		              static_cast<int>(f->active_cfg.scaling_type));
		UpdateStatus(f, status_buf);
		blog(LOG_INFO, "[obs-lossless-scaling-bridge] %s", status_buf);
	} else if (need_dynamic) {
		f->bridge.UpdateDynamicConfig(next_cfg);
		f->active_cfg = next_cfg;
	}

	if (!f->texrender) {
		f->texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		if (!f->texrender) {
			obs_source_skip_video_filter(f->source);
			return;
		}
		f->processed_frame = false;
	}

	const uint32_t out_w = f->bridge.OutputWidth();
	const uint32_t out_h = f->bridge.OutputHeight();
	if (!f->out_gs_tex || f->out_tex_w != out_w || f->out_tex_h != out_h) {
		if (f->out_gs_tex) {
			gs_texture_destroy(f->out_gs_tex);
			f->out_gs_tex = nullptr;
		}
		f->out_gs_tex = gs_texture_create(out_w, out_h, GS_RGBA, 1, nullptr, 0);
		if (!f->out_gs_tex) {
			obs_source_skip_video_filter(f->source);
			return;
		}
		f->out_tex_w = out_w;
		f->out_tex_h = out_h;
		f->processed_frame = false;
	}

	if (!f->processed_frame) {
		gs_texrender_reset(f->texrender);
		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
		bool captured = false;
		if (gs_texrender_begin(f->texrender, cx, cy)) {
			struct vec4 clear_color{};
			gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
			gs_ortho(0.0f, static_cast<float>(cx), 0.0f, static_cast<float>(cy), -100.0f, 100.0f);

			const uint32_t flags = obs_source_get_output_flags(target);
			const bool custom_draw = (flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
			const bool async = (flags & OBS_SOURCE_ASYNC) != 0;
			if (target == parent && !custom_draw && !async) {
				obs_source_default_render(target);
			} else {
				obs_source_video_render(target);
			}

			gs_texrender_end(f->texrender);
			captured = true;
		}
		gs_blend_state_pop();

		if (!captured) {
			obs_source_skip_video_filter(f->source);
			return;
		}

		gs_texture_t *src_gs_tex = gs_texrender_get_texture(f->texrender);
		auto *src_d3d = src_gs_tex ? reinterpret_cast<ID3D11Texture2D *>(gs_texture_get_obj(src_gs_tex)) : nullptr;
		if (!src_d3d) {
			obs_source_skip_video_filter(f->source);
			return;
		}

		double canvas_fps = 30.0;
		struct obs_video_info ovi{};
		if (obs_get_video_info(&ovi) && ovi.fps_den > 0 && ovi.fps_num > 0) {
			canvas_fps = static_cast<double>(ovi.fps_num) / static_cast<double>(ovi.fps_den);
		}

		ID3D11Texture2D *ls_out = nullptr;
		if (!f->bridge.ProcessTick(src_d3d, f->last_dt, canvas_fps, &ls_out) || !ls_out) {
			obs_source_skip_video_filter(f->source);
			return;
		}

		auto *out_d3d = reinterpret_cast<ID3D11Texture2D *>(gs_texture_get_obj(f->out_gs_tex));
		if (!out_d3d) {
			obs_source_skip_video_filter(f->source);
			return;
		}
		f->d3d_ctx->CopyResource(out_d3d, ls_out);
		f->processed_frame = true;

		++f->rendered_frames;
		if (f->rendered_frames == 1 || f->rendered_frames == 5) {
			blog(LOG_INFO,
			     "[obs-lossless-scaling-bridge] Frame %llu: in=%ux%u out=%ux%u probe_nonzero=%u/%u analyzed=%llu t=%.2f",
			     static_cast<unsigned long long>(f->rendered_frames),
			     cx, cy, out_w, out_h,
			     f->bridge.LastProbeNonZeroPixels(), cx * 4u,
			     static_cast<unsigned long long>(f->bridge.AnalyzedFrames()),
			     f->bridge.LastPhaseT());
		}
		if ((f->rendered_frames % 60) == 1) {
			char mode_buf[64];
			if (f->active_cfg.cadence_mode == lsfg::CadenceMode::FixedCadence) {
				std::snprintf(mode_buf, sizeof(mode_buf), "Mult=%dx | Canvas %.2f FPS",
				              f->active_cfg.fg_multiplier, canvas_fps);
			} else {
				const double effective_target_fps =
				    (f->active_cfg.target_fps > 0.0) ? f->active_cfg.target_fps : canvas_fps;
				std::snprintf(mode_buf, sizeof(mode_buf), "Target %.2f FPS | Canvas %.2f FPS",
				              effective_target_fps, canvas_fps);
			}
			char status_buf[320];
			std::snprintf(status_buf, sizeof(status_buf),
			              "Running (%ux%u -> %ux%u | %s [%s%s] | Src: %llu | %s | t=%.2f)",
			              cx, cy, out_w, out_h,
			              f->bridge.ActiveGpuName().c_str(),
			              lsfg::TransferModeName(f->bridge.ActiveTransferMode()),
			              f->bridge.IsAsyncPipelineActive() ? " Async" : "",
			              static_cast<unsigned long long>(f->bridge.AnalyzedFrames()),
			              mode_buf, f->bridge.LastPhaseT());
			UpdateStatus(f, status_buf);
		}
	}

	gs_effect_t *default_fx = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (!default_fx) {
		obs_source_skip_video_filter(f->source);
		return;
	}

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);

	gs_eparam_t *image = gs_effect_get_param_by_name(default_fx, "image");
	if (image) {
		gs_effect_set_texture_srgb(image, f->out_gs_tex);
	}
	gs_eparam_t *multiplier = gs_effect_get_param_by_name(default_fx, "multiplier");
	if (multiplier) {
		gs_effect_set_float(multiplier, 1.0f);
	}
	while (gs_effect_loop(default_fx, "Draw")) {
		gs_draw_sprite(f->out_gs_tex, 0, out_w, out_h);
	}

	gs_enable_framebuffer_srgb(prev_srgb);
}

} // namespace

void register_lossless_scaling_filter() {
	struct obs_source_info info{};
	info.id = kFilterId;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = FilterGetName;
	info.create = FilterCreate;
	info.destroy = FilterDestroy;
	info.get_width = FilterGetWidth;
	info.get_height = FilterGetHeight;
	info.get_defaults = FilterGetDefaults;
	info.get_properties = FilterGetProperties;
	info.update = FilterUpdate;
	info.video_tick = FilterVideoTick;
	info.video_render = FilterVideoRender;

	obs_register_source_s(&info, sizeof(info));
}
