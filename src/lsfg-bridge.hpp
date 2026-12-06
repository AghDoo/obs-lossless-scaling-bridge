#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <dxgi.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lsfg {

enum class TransferMode : int32_t {
	SameGpuZeroCopy = 0,
	CrossGpuShared = 1,
	CrossGpuStaging = 2,
};

struct GpuAdapterInfo {
	std::string id;
	std::string name;
	uint32_t vendor_id = 0;
	uint32_t device_id = 0;
	uint32_t subsys_id = 0;
	uint32_t ordinal = 0;
	uint64_t luid = 0;
	uint64_t vram_bytes = 0;
};

std::vector<GpuAdapterInfo> EnumerateHardwareGpus();
bool QueryDeviceAdapterInfo(ID3D11Device *device, GpuAdapterInfo &out_info);
const char *TransferModeName(TransferMode mode);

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
	    L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll";
	std::string compute_gpu_id = "auto"; // "auto" or "<Vendor>:<Device>:<SubSys>:<Ordinal>"
	bool async_cross_gpu = true;         // Pipelined worker thread when using a separate compute GPU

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
	uint64_t AnalyzedFrames() const {
		return worker_running_ ? worker_analyzed_frames_.load() : analyzed_frames_;
	}
	float LastPhaseT() const { return last_phase_t_; }
	uint32_t LastProbeNonZeroPixels() const { return last_probe_nonzero_pixels_; }
	const std::string &ActiveGpuName() const { return compute_gpu_name_; }
	TransferMode ActiveTransferMode() const { return transfer_mode_; }
	bool IsAsyncPipelineActive() const { return worker_running_; }
	uint64_t CompletedAsyncFrames() const { return completed_async_frames_.load(); }

private:
	struct D3D11StateGuard;

	bool LoadLosslessDll(const std::wstring &path);
	void UnloadLosslessDll();
	bool SelectComputeDevice();
	void ReleaseComputeDevice();
	bool QueryVendorId();
	bool CreateD3D11Resources();
	void DestroyD3D11Resources();
	bool CreateCrossGpuResources();
	bool TryCreateCrossGpuSharedResources();
	void DestroyCrossGpuResources();
	bool UploadSourceToCompute(ID3D11Texture2D *src_tex);
	bool DownloadComputeToObs(ID3D11Texture2D *compute_tex);
	void StartAsyncWorker();
	void StopAsyncWorker();
	void AsyncWorkerLoop();
	bool ExecuteComputeTickOnWorker(bool has_new_input, int input_slot, bool fg_enabled,
	                                float phase_t, float tolerance);
	bool PullAsyncOutputToObs();
	bool ProcessTickAsync(ID3D11Texture2D *src_tex, float dt_seconds, double canvas_fps,
	                      ID3D11Texture2D **out_tex);
	bool CreatePipelineInstances();
	void DestroyPipelineInstances();
	void ApplyGlobalSettings();
	bool DetectNewSourceFrame(ID3D11Texture2D *src_tex);
	bool RunScalingEffect(ID3D11ShaderResourceView *input_srv, ID3D11Texture2D **out_tex);

	ID3D11Device *obs_device_ = nullptr;
	ID3D11DeviceContext *obs_ctx_ = nullptr;
	ID3D11Device *compute_device_ = nullptr;
	ID3D11DeviceContext *compute_ctx_ = nullptr;
	bool owns_compute_device_ = false;
	uint32_t vendor_id_ = 0;
	std::string compute_gpu_name_;
	TransferMode transfer_mode_ = TransferMode::SameGpuZeroCopy;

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

	// Cross-GPU transfer resources (only allocated when owns_compute_device_ == true)
	ID3D11Texture2D *obs_output_tex_ = nullptr;
	ID3D11Texture2D *in_shared_obs_tex_ = nullptr;
	ID3D11Texture2D *in_shared_compute_tex_ = nullptr;
	ID3D11Texture2D *out_shared_compute_tex_ = nullptr;
	ID3D11Texture2D *out_shared_obs_tex_ = nullptr;
	IDXGIKeyedMutex *in_mutex_obs_ = nullptr;
	IDXGIKeyedMutex *in_mutex_compute_ = nullptr;
	IDXGIKeyedMutex *out_mutex_compute_ = nullptr;
	IDXGIKeyedMutex *out_mutex_obs_ = nullptr;
	ID3D11Texture2D *in_staging_obs_tex_ = nullptr;
	ID3D11Texture2D *out_staging_compute_tex_ = nullptr;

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

	// Async cross-GPU pipeline state (worker owns compute_ctx_; caller owns obs_ctx_)
	std::thread worker_thread_;
	bool worker_running_ = false;
	bool worker_stop_ = false;
	std::mutex async_mutex_;
	std::condition_variable worker_cv_;
	std::condition_variable host_cv_;

	std::vector<uint8_t> async_in_buf_[3];
	uint32_t async_in_row_bytes_ = 0;
	int in_host_slot_ = 0;
	int in_pending_slot_ = 1;
	int in_worker_slot_ = 2;

	std::vector<uint8_t> async_out_buf_[3];
	uint32_t async_out_row_bytes_ = 0;
	int out_host_slot_ = 0;
	int out_ready_slot_ = 1;
	int out_worker_slot_ = 2;
	bool has_ready_output_ = false;

	bool shared_input_ready_ = false;
	bool shared_output_ready_ = false;

	bool has_pending_job_ = false;
	bool pending_has_new_input_ = false;
	bool pending_fg_enabled_ = true;
	float pending_phase_t_ = 1.0f;
	float pending_tolerance_ = 0.05f;
	bool pending_apply_settings_ = false;
	bool has_ever_produced_output_ = false;
	uint64_t submitted_source_frames_ = 0;
	std::atomic<uint64_t> worker_analyzed_frames_{0};
	std::atomic<uint64_t> completed_async_frames_{0};
};

} // namespace lsfg
