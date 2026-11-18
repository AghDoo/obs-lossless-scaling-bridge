#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

enum class ScalingType : int32_t {
	Off = 0,
	LS1 = 1,
	FSR = 2,
	NIS = 3,
	SGSR = 4,
	BicubicCAS = 5,
	Anime4K = 6,
	XBR = 7,
	SharpBilinear = 8,
	Integer = 9,
	Nearest = 10,
};

enum class CadenceMode : int32_t {
	FixedCadence = 0,
	AdaptiveTimestamp = 1,
};

struct Config {
	std::wstring dll_path =
	    L"E:\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll";

	// Frame Generation (LSFG 3.1)
	bool fg_enabled = true;
	CadenceMode cadence_mode = CadenceMode::FixedCadence;
	double source_fps = 24000.0 / 1001.0; // 23.976 FPS
	double target_fps = 0.0;              // 0.0 = follow OBS canvas FPS; > 0.0 = explicit target FPS
	int32_t fg_multiplier = 0;            // 0 = legacy source_fps/target_fps; >= 2 = fixed multiplier (2..20)
	int32_t fg_flow_scale = 100;          // 25 .. 100 (%)
	bool fg_perf_mode = false;            // false = Balanced, true = Performance
	float timestamp_tolerance = 0.05f;    // Snap threshold near 0.0 and 1.0

	// Scaling / Sharpening
	ScalingType scaling_type = ScalingType::Off;
	int32_t scaling_subtype = 0; // LS1: 0=Balanced,1=Perf; FSR: 0=Orig,1=Opt; Anime4K: 0=S..4=UL
	float scale_factor = 1.0f;   // 1.0 .. 4.0
	int32_t sharpness = 3;       // 1 .. 10
	bool anime4k_vrs = false;
};

class Bridge {
public:
	Bridge() = default;
	~Bridge();

	Bridge(const Bridge &) = delete;
	Bridge &operator=(const Bridge &) = delete;

	bool Configure(ID3D11Device *device, ID3D11DeviceContext *context, uint32_t input_width,
	               uint32_t input_height, const Config &cfg);
	void UpdateDynamicConfig(const Config &cfg);

	void Shutdown();

	// Automatic cadence-driven frame generation + scaling for OBS ticks
	bool ProcessTick(ID3D11Texture2D *src_tex, float dt_seconds, double canvas_fps,
	                 ID3D11Texture2D **out_tex);

	// Explicit headless API for deterministic testing and fine control
	bool PushFrame(ID3D11Texture2D *src_tex);
	bool RenderAtPhase(float t, ID3D11Texture2D **out_tex);

	bool IsReady() const { return ready_; }
	uint32_t OutputWidth() const { return output_width_; }
	uint32_t OutputHeight() const { return output_height_; }
	const std::string &LastError() const { return last_error_; }
	uint64_t AnalyzedFrames() const { return analyzed_frames_; }
	float LastPhaseT() const { return last_phase_t_; }
	uint32_t LastProbeNonZeroPixels() const { return last_probe_nonzero_pixels_; }

private:
	struct D3D11StateGuard;

	bool LoadLosslessDll(const std::wstring &path);
	void UnloadLosslessDll();
	bool QueryVendorId();
	bool CreateD3D11Resources();
	void DestroyD3D11Resources();
	bool CreatePipelineInstances();
	void DestroyPipelineInstances();
	void ApplyGlobalSettings();
	bool DetectNewSourceFrame(ID3D11Texture2D *src_tex);
	bool RunScalingEffect(ID3D11ShaderResourceView *input_srv, ID3D11Texture2D **out_tex);

	ID3D11Device *device_ = nullptr;
	ID3D11DeviceContext *context_ = nullptr;
	uint32_t vendor_id_ = 0;

	HMODULE dll_ = nullptr;
	std::wstring loaded_dll_path_;

	// Resolved Lossless.dll entry points (verified for Lossless.dll TS=0x68914EFB, Size=0x732000)
	void *fn_apply_settings_ = nullptr;
	void *fn_create_scaling_effect_ = nullptr;
	void *fn_lsfg3_ctor_ = nullptr;
	void *fn_lsfg3_init_resources_ = nullptr;
	void *fn_lsfg3_load_shaders_ = nullptr;
	void *fn_lsfg3_push_frame_ = nullptr;
	void *fn_lsfg3_analyze_frame_ = nullptr;
	void *fn_lsfg3_interpolate_ = nullptr;
	void *fn_lsfg3_release_ = nullptr;

	// Native Lossless.dll engine objects
	void *lsfg3_ = nullptr;
	void *scaling_effect_ = nullptr;

	// D3D11 textures & views owned by Bridge
	ID3D11Texture2D *input_copy_tex_ = nullptr;
	ID3D11ShaderResourceView *input_copy_srv_ = nullptr;

	ID3D11Texture2D *output_tex_ = nullptr;
	ID3D11UnorderedAccessView *output_uav_ = nullptr;
	ID3D11ShaderResourceView *output_srv_ = nullptr;

	ID3D11Texture2D *probe_staging_tex_ = nullptr;
	ID3D11SamplerState *point_sampler_ = nullptr;
	ID3D11SamplerState *linear_sampler_ = nullptr;

	Config cfg_{};
	uint32_t input_width_ = 0;
	uint32_t input_height_ = 0;
	uint32_t output_width_ = 0;
	uint32_t output_height_ = 0;

	bool ready_ = false;
	std::string last_error_;

	// Cadence & duplicate-frame detection state
	std::vector<uint8_t> prev_probe_bytes_;
	bool has_probe_baseline_ = false;
	uint64_t analyzed_frames_ = 0;
	uint32_t duplicate_streak_ = 0;
	double cadence_phase_ = 0.0;
	double elapsed_since_new_frame_ = 0.0;
	double smoothed_src_interval_ = 1.0 / (24000.0 / 1001.0);
	double target_frame_accum_ = 0.0;
	bool new_source_since_last_render_ = false;
	uint32_t fixed_step_index_ = 0;
	bool snap_to_latest_ = false;
	bool prev_was_extreme_luma_ = false;
	int32_t prev_avg_luma_ = -1;
	float last_phase_t_ = 1.0f;
	uint32_t last_probe_nonzero_pixels_ = 0;
};

} // namespace lsfg
