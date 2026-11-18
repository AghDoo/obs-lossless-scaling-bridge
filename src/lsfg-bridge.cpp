#include "lsfg-bridge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dxgi.h>

namespace lsfg {

namespace {

// Verified PE signature of Lossless Scaling v3.2.1 Lossless.dll
constexpr uint32_t kExpectedTimeDateStamp = 0x68914EFBu;
constexpr uint32_t kExpectedSizeOfImage = 0x00732000u;
constexpr size_t kLsfg3ObjectSize = 0x11F8u;

// Verified RVAs in Lossless.dll (TS=0x68914EFB)
constexpr uintptr_t kRvaCreateScalingEffect = 0x10590;
constexpr uintptr_t kRvaLsfg3Ctor = 0x11E00;
constexpr uintptr_t kRvaLsfg3InitResources = 0x1E890;
constexpr uintptr_t kRvaLsfg3LoadShaders = 0x1FE10;
constexpr uintptr_t kRvaLsfg3PushFrame = 0x20260;
constexpr uintptr_t kRvaLsfg3AnalyzeFrame = 0x20D90;
constexpr uintptr_t kRvaLsfg3Interpolate = 0x21940;
constexpr uintptr_t kRvaLsfg3ReleaseResources = 0x24670;

using ApplySettingsFn = void(__fastcall *)(
    int scalingMode, int scalingFitMode, int scalingType, int scalingSubtype,
    float scaleFactor, bool resizeBeforeScale, int sharpness, bool vrs,
    int frameGenerationType, int frameGenerationSize, int frameGenerationMode,
    float frameGenerationMultiplier, float frameGenerationTarget, int frameGenerationFlowScale,
    bool clipCursor, bool cursorSensitivity, bool hideCursor, bool scaleCursor,
    int syncMode, int maxFrameLatency, bool gsyncSupport, bool hdrSupport,
    int captureApi, int queueTarget, bool drawFps, int gpuId, int displayId,
    int captureOffsetLeft, int captureOffsetTop, int captureOffsetRight,
    int captureOffsetBottom, bool multiDisplayMode);

using CreateScalingEffectFn = void *(__fastcall *)();
using Lsfg3CtorFn = void *(__fastcall *)(void *self);
using Lsfg3InitResourcesFn = int(__fastcall *)(void *self, int width, int height, int crop_left,
                                               int crop_top, int dxgi_format, bool is_hdr,
                                               int vendor_id);
using Lsfg3LoadShadersFn = int(__fastcall *)(void *self);
using Lsfg3PushFrameFn = void(__fastcall *)(void *self, ID3D11ShaderResourceView *input_srv);
using Lsfg3AnalyzeFrameFn = void(__fastcall *)(void *self);
using Lsfg3InterpolateFn = void(__fastcall *)(void *self, ID3D11ShaderResourceView **out_srv,
                                             float t, float tolerance);
using Lsfg3ReleaseFn = void(__fastcall *)(void *self);

using EffectDtorFn = void(__fastcall *)(void *effect, int delete_flags);
using EffectInitFn = void(__fastcall *)(void *effect, bool has_frame_gen);
using EffectReleaseFn = void(__fastcall *)(void *effect);
using EffectRenderFn = void(__fastcall *)(void *effect, ID3D11ShaderResourceView *input_srv);

template <typename T>
inline void SafeRelease(T *&ptr) {
	if (ptr) {
		ptr->Release();
		ptr = nullptr;
	}
}

inline void *RvaPtr(HMODULE mod, uintptr_t rva) {
	return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(mod) + rva);
}

bool ValidateLosslessPe(HMODULE mod, std::string &err) {
	const auto *base = reinterpret_cast<const uint8_t *>(mod);
	const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
		err = "Lossless.dll is not a valid PE image (bad DOS signature)";
		return false;
	}
	const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE ||
	    nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
		err = "Lossless.dll is not a 64-bit PE+ image";
		return false;
	}
	const uint32_t ts = nt->FileHeader.TimeDateStamp;
	const uint32_t img_size = nt->OptionalHeader.SizeOfImage;
	if (ts != kExpectedTimeDateStamp || img_size != kExpectedSizeOfImage) {
		char buf[256];
		std::snprintf(buf, sizeof(buf),
		              "Lossless.dll version mismatch (found TimeDateStamp=0x%08X SizeOfImage=0x%08X, "
		              "expected 0x%08X / 0x%08X)",
		              ts, img_size, kExpectedTimeDateStamp, kExpectedSizeOfImage);
		err = buf;
		return false;
	}
	return true;
}

} // namespace

// Saves and restores the D3D11 compute shader stage so Lossless.dll never corrupts OBS graphics state.
struct Bridge::D3D11StateGuard {
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11ComputeShader *cs = nullptr;
	ID3D11ShaderResourceView *srvs[8] = {};
	ID3D11UnorderedAccessView *uavs[8] = {};
	ID3D11Buffer *cbufs[4] = {};
	ID3D11SamplerState *samplers[4] = {};

	explicit D3D11StateGuard(ID3D11DeviceContext *c) : ctx(c) {
		if (!ctx) return;
		ctx->CSGetShader(&cs, nullptr, nullptr);
		ctx->CSGetShaderResources(0, 8, srvs);
		ctx->CSGetUnorderedAccessViews(0, 8, uavs);
		ctx->CSGetConstantBuffers(0, 4, cbufs);
		ctx->CSGetSamplers(0, 4, samplers);
	}

	~D3D11StateGuard() {
		if (!ctx) return;
		ID3D11ShaderResourceView *null_srvs[8] = {};
		ID3D11UnorderedAccessView *null_uavs[8] = {};
		ctx->CSSetShaderResources(0, 8, null_srvs);
		ctx->CSSetUnorderedAccessViews(0, 8, null_uavs, nullptr);

		ctx->CSSetShader(cs, nullptr, 0);
		ctx->CSSetShaderResources(0, 8, srvs);
		ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		ctx->CSSetConstantBuffers(0, 4, cbufs);
		ctx->CSSetSamplers(0, 4, samplers);

		SafeRelease(cs);
		for (auto *&p : srvs) SafeRelease(p);
		for (auto *&p : uavs) SafeRelease(p);
		for (auto *&p : cbufs) SafeRelease(p);
		for (auto *&p : samplers) SafeRelease(p);
	}
};

Bridge::~Bridge() {
	Shutdown();
}

void Bridge::Shutdown() {
	DestroyPipelineInstances();
	DestroyD3D11Resources();
	UnloadLosslessDll();
	device_ = nullptr;
	context_ = nullptr;
	ready_ = false;
}

bool Bridge::LoadLosslessDll(const std::wstring &path) {
	if (dll_ && loaded_dll_path_ == path) {
		return true;
	}
	UnloadLosslessDll();

	HMODULE mod = LoadLibraryExW(
	    path.c_str(), nullptr,
	    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!mod) {
		mod = LoadLibraryW(path.c_str());
	}
	if (!mod) {
		char buf[128];
		std::snprintf(buf, sizeof(buf), "Failed to load Lossless.dll (Win32 error %lu)",
		              GetLastError());
		last_error_ = buf;
		return false;
	}

	if (!ValidateLosslessPe(mod, last_error_)) {
		FreeLibrary(mod);
		return false;
	}

	void *apply_fn = reinterpret_cast<void *>(GetProcAddress(mod, "ApplySettings"));
	if (!apply_fn) {
		last_error_ = "Lossless.dll missing ApplySettings export";
		FreeLibrary(mod);
		return false;
	}

	dll_ = mod;
	loaded_dll_path_ = path;
	fn_apply_settings_ = apply_fn;
	fn_create_scaling_effect_ = RvaPtr(mod, kRvaCreateScalingEffect);
	fn_lsfg3_ctor_ = RvaPtr(mod, kRvaLsfg3Ctor);
	fn_lsfg3_init_resources_ = RvaPtr(mod, kRvaLsfg3InitResources);
	fn_lsfg3_load_shaders_ = RvaPtr(mod, kRvaLsfg3LoadShaders);
	fn_lsfg3_push_frame_ = RvaPtr(mod, kRvaLsfg3PushFrame);
	fn_lsfg3_analyze_frame_ = RvaPtr(mod, kRvaLsfg3AnalyzeFrame);
	fn_lsfg3_interpolate_ = RvaPtr(mod, kRvaLsfg3Interpolate);
	fn_lsfg3_release_ = RvaPtr(mod, kRvaLsfg3ReleaseResources);
	return true;
}

void Bridge::UnloadLosslessDll() {
	if (dll_) {
		FreeLibrary(dll_);
		dll_ = nullptr;
	}
	loaded_dll_path_.clear();
	fn_apply_settings_ = nullptr;
	fn_create_scaling_effect_ = nullptr;
	fn_lsfg3_ctor_ = nullptr;
	fn_lsfg3_init_resources_ = nullptr;
	fn_lsfg3_load_shaders_ = nullptr;
	fn_lsfg3_push_frame_ = nullptr;
	fn_lsfg3_analyze_frame_ = nullptr;
	fn_lsfg3_interpolate_ = nullptr;
	fn_lsfg3_release_ = nullptr;
}

bool Bridge::QueryVendorId() {
	vendor_id_ = 0;
	if (!device_) return false;
	IDXGIDevice *dxgi_dev = nullptr;
	if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_dev))) &&
	    dxgi_dev) {
		IDXGIAdapter *adapter = nullptr;
		if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(adapter->GetDesc(&desc))) {
				vendor_id_ = desc.VendorId;
			}
			adapter->Release();
		}
		dxgi_dev->Release();
	}
	return true;
}

bool Bridge::CreateD3D11Resources() {
	DestroyD3D11Resources();
	if (!device_ || input_width_ == 0 || input_height_ == 0 || output_width_ == 0 ||
	    output_height_ == 0) {
		last_error_ = "Invalid device or texture dimensions";
		return false;
	}

	D3D11_TEXTURE2D_DESC in_desc{};
	in_desc.Width = input_width_;
	in_desc.Height = input_height_;
	in_desc.MipLevels = 1;
	in_desc.ArraySize = 1;
	in_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	in_desc.SampleDesc.Count = 1;
	in_desc.Usage = D3D11_USAGE_DEFAULT;
	in_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	if (FAILED(device_->CreateTexture2D(&in_desc, nullptr, &input_copy_tex_))) {
		last_error_ = "Failed to create input_copy_tex_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(device_->CreateShaderResourceView(input_copy_tex_, nullptr, &input_copy_srv_))) {
		last_error_ = "Failed to create input_copy_srv_";
		DestroyD3D11Resources();
		return false;
	}

	D3D11_TEXTURE2D_DESC out_desc{};
	out_desc.Width = output_width_;
	out_desc.Height = output_height_;
	out_desc.MipLevels = 1;
	out_desc.ArraySize = 1;
	out_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	out_desc.SampleDesc.Count = 1;
	out_desc.Usage = D3D11_USAGE_DEFAULT;
	out_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	if (FAILED(device_->CreateTexture2D(&out_desc, nullptr, &output_tex_))) {
		last_error_ = "Failed to create output_tex_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(device_->CreateUnorderedAccessView(output_tex_, nullptr, &output_uav_))) {
		last_error_ = "Failed to create output_uav_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(device_->CreateShaderResourceView(output_tex_, nullptr, &output_srv_))) {
		last_error_ = "Failed to create output_srv_";
		DestroyD3D11Resources();
		return false;
	}

	D3D11_TEXTURE2D_DESC probe_desc{};
	probe_desc.Width = input_width_;
	probe_desc.Height = 4;
	probe_desc.MipLevels = 1;
	probe_desc.ArraySize = 1;
	probe_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	probe_desc.SampleDesc.Count = 1;
	probe_desc.Usage = D3D11_USAGE_STAGING;
	probe_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(device_->CreateTexture2D(&probe_desc, nullptr, &probe_staging_tex_))) {
		last_error_ = "Failed to create probe_staging_tex_";
		DestroyD3D11Resources();
		return false;
	}

	D3D11_SAMPLER_DESC samp{};
	samp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
	samp.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(device_->CreateSamplerState(&samp, &point_sampler_))) {
		last_error_ = "Failed to create point_sampler_";
		DestroyD3D11Resources();
		return false;
	}

	samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	if (FAILED(device_->CreateSamplerState(&samp, &linear_sampler_))) {
		last_error_ = "Failed to create linear_sampler_";
		DestroyD3D11Resources();
		return false;
	}

	return true;
}

void Bridge::DestroyD3D11Resources() {
	SafeRelease(linear_sampler_);
	SafeRelease(point_sampler_);
	SafeRelease(probe_staging_tex_);
	SafeRelease(output_srv_);
	SafeRelease(output_uav_);
	SafeRelease(output_tex_);
	SafeRelease(input_copy_srv_);
	SafeRelease(input_copy_tex_);
}

void Bridge::ApplyGlobalSettings() {
	auto apply = reinterpret_cast<ApplySettingsFn>(fn_apply_settings_);
	const int scaling_type = static_cast<int>(cfg_.scaling_type);
	const int fg_type = cfg_.fg_enabled ? 1 : 0; // 1 = LSFG3
	const int fg_size = cfg_.fg_perf_mode ? 1 : 0;
	const int fg_mode = (cfg_.cadence_mode == CadenceMode::AdaptiveTimestamp) ? 1 : 0;
	const float fg_target = (cfg_.target_fps > 0.0) ? static_cast<float>(cfg_.target_fps) : 60.0f;
	const float fg_mult = (cfg_.fg_multiplier >= 2) ? static_cast<float>(std::clamp(cfg_.fg_multiplier, 2, 20)) : 2.0f;

	apply(
	    /*scalingMode=*/1, // Custom
	    /*scalingFitMode=*/0,
	    /*scalingType=*/scaling_type,
	    /*scalingSubtype=*/cfg_.scaling_subtype,
	    /*scaleFactor=*/cfg_.scale_factor,
	    /*resizeBeforeScale=*/false,
	    /*sharpness=*/std::clamp(cfg_.sharpness, 1, 10),
	    /*vrs=*/cfg_.anime4k_vrs,
	    /*frameGenerationType=*/fg_type,
	    /*frameGenerationSize=*/fg_size,
	    /*frameGenerationMode=*/fg_mode,
	    /*frameGenerationMultiplier=*/fg_mult,
	    /*frameGenerationTarget=*/fg_target,
	    /*frameGenerationFlowScale=*/std::clamp(cfg_.fg_flow_scale, 25, 100),
	    /*clipCursor=*/false,
	    /*cursorSensitivity=*/false,
	    /*hideCursor=*/false,
	    /*scaleCursor=*/false,
	    /*syncMode=*/0,
	    /*maxFrameLatency=*/3,
	    /*gsyncSupport=*/false,
	    /*hdrSupport=*/false,
	    /*captureApi=*/0,
	    /*queueTarget=*/1,
	    /*drawFps=*/false,
	    /*gpuId=*/0,
	    /*displayId=*/0,
	    /*captureOffsetLeft=*/0,
	    /*captureOffsetTop=*/0,
	    /*captureOffsetRight=*/0,
	    /*captureOffsetBottom=*/0,
	    /*multiDisplayMode=*/false);
}

bool Bridge::CreatePipelineInstances() {
	DestroyPipelineInstances();
	ApplyGlobalSettings();

	if (cfg_.fg_enabled) {
		void *obj = std::calloc(1, kLsfg3ObjectSize);
		if (!obj) {
			last_error_ = "Out of memory allocating LSFG3 instance";
			return false;
		}
		auto ctor = reinterpret_cast<Lsfg3CtorFn>(fn_lsfg3_ctor_);
		ctor(obj);

		auto *p = reinterpret_cast<uint8_t *>(obj);
		*reinterpret_cast<uint32_t *>(p + 0x08) = cfg_.fg_perf_mode ? 1u : 0u;
		*reinterpret_cast<uint32_t *>(p + 0x1C) = 1u; // ui_detection_rate
		*reinterpret_cast<float *>(p + 0x20) = 0.5f;  // ui_detection_threshold
		*reinterpret_cast<uint32_t *>(p + 0x24) = 0u; // 0 = normal interpolated output (non-zero = R8 UI mask debug view)
		*reinterpret_cast<uint32_t *>(p + 0x28) = input_width_;
		*reinterpret_cast<uint32_t *>(p + 0x2C) = input_height_;
		*reinterpret_cast<float *>(p + 0x38) =
		    static_cast<float>(std::clamp(cfg_.fg_flow_scale, 25, 100)) / 100.0f;
		*reinterpret_cast<uint32_t *>(p + 0x3C) = 0u;
		*reinterpret_cast<ID3D11Device **>(p + 0x50) = device_;
		*reinterpret_cast<ID3D11DeviceContext **>(p + 0x58) = context_;

		auto init_res = reinterpret_cast<Lsfg3InitResourcesFn>(fn_lsfg3_init_resources_);
		const int hr_init = init_res(obj, static_cast<int>(input_width_),
		                             static_cast<int>(input_height_), 0, 0,
		                             static_cast<int>(DXGI_FORMAT_R8G8B8A8_UNORM), false,
		                             static_cast<int>(vendor_id_));
		if (hr_init < 0) {
			char buf[128];
			std::snprintf(buf, sizeof(buf), "LSFG3::InitResources failed (HRESULT 0x%08X)",
			              static_cast<uint32_t>(hr_init));
			last_error_ = buf;
			auto rel = reinterpret_cast<Lsfg3ReleaseFn>(fn_lsfg3_release_);
			rel(obj);
			std::free(obj);
			return false;
		}

		auto load_sh = reinterpret_cast<Lsfg3LoadShadersFn>(fn_lsfg3_load_shaders_);
		const int hr_sh = load_sh(obj);
		if (hr_sh < 0) {
			char buf[128];
			std::snprintf(buf, sizeof(buf), "LSFG3::LoadShaders failed (HRESULT 0x%08X)",
			              static_cast<uint32_t>(hr_sh));
			last_error_ = buf;
			auto rel = reinterpret_cast<Lsfg3ReleaseFn>(fn_lsfg3_release_);
			rel(obj);
			std::free(obj);
			return false;
		}

		lsfg3_ = obj;
	}

	if (cfg_.scaling_type != ScalingType::Off) {
		auto create_fx = reinterpret_cast<CreateScalingEffectFn>(fn_create_scaling_effect_);
		void *fx = create_fx();
		if (!fx) {
			last_error_ = "CreateScalingEffect returned nullptr";
			DestroyPipelineInstances();
			return false;
		}

		auto *e = reinterpret_cast<uint8_t *>(fx);
		*reinterpret_cast<ID3D11Device **>(e + 0x10) = device_;
		*reinterpret_cast<ID3D11DeviceContext **>(e + 0x18) = context_;
		*reinterpret_cast<ID3D11SamplerState **>(e + 0x30) = point_sampler_;
		*reinterpret_cast<ID3D11SamplerState **>(e + 0x38) = linear_sampler_;
		*reinterpret_cast<ID3D11UnorderedAccessView **>(e + 0x70) = output_uav_;

		*reinterpret_cast<int32_t *>(e + 0x3A8) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3AC) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3B0) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3B4) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3B8) = static_cast<int32_t>(input_width_);
		*reinterpret_cast<int32_t *>(e + 0x3BC) = static_cast<int32_t>(input_height_);
		*reinterpret_cast<int32_t *>(e + 0x3C0) = static_cast<int32_t>(input_width_);
		*reinterpret_cast<int32_t *>(e + 0x3C4) = static_cast<int32_t>(input_height_);
		*reinterpret_cast<int32_t *>(e + 0x3D8) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3DC) = 0;
		*reinterpret_cast<int32_t *>(e + 0x3E0) = static_cast<int32_t>(output_width_);
		*reinterpret_cast<int32_t *>(e + 0x3E4) = static_cast<int32_t>(output_height_);
		*reinterpret_cast<uint8_t *>(e + 0x409) = 0; // is_hdr = false
		*reinterpret_cast<uint32_t *>(e + 0x40C) = vendor_id_;
		*reinterpret_cast<uint32_t *>(e + 0x418) = vendor_id_;

		void **vt = *reinterpret_cast<void ***>(fx);
		auto fx_init = reinterpret_cast<EffectInitFn>(vt[1]);
		fx_init(fx, cfg_.fg_enabled);

		scaling_effect_ = fx;
	}

	return true;
}

void Bridge::DestroyPipelineInstances() {
	if (scaling_effect_) {
		auto *e = reinterpret_cast<uint8_t *>(scaling_effect_);
		void **vt = *reinterpret_cast<void ***>(scaling_effect_);

		// Clear borrowed COM references so Effect::ReleaseResources will not release OBS objects
		*reinterpret_cast<void **>(e + 0x10) = nullptr;
		*reinterpret_cast<void **>(e + 0x18) = nullptr;
		*reinterpret_cast<void **>(e + 0x30) = nullptr;
		*reinterpret_cast<void **>(e + 0x38) = nullptr;
		*reinterpret_cast<void **>(e + 0x70) = nullptr;

		auto fx_rel = reinterpret_cast<EffectReleaseFn>(vt[2]);
		fx_rel(scaling_effect_);

		auto fx_dtor = reinterpret_cast<EffectDtorFn>(vt[0]);
		fx_dtor(scaling_effect_, 1);
		scaling_effect_ = nullptr;
	}

	if (lsfg3_) {
		auto rel = reinterpret_cast<Lsfg3ReleaseFn>(fn_lsfg3_release_);
		rel(lsfg3_);
		std::free(lsfg3_);
		lsfg3_ = nullptr;
	}
}

bool Bridge::Configure(ID3D11Device *device, ID3D11DeviceContext *context, uint32_t input_width,
                       uint32_t input_height, const Config &cfg) {
	ready_ = false;
	last_error_.clear();

	if (!device || !context || input_width == 0 || input_height == 0) {
		last_error_ = "Invalid D3D11 device or zero source dimensions";
		return false;
	}

	Config normalized = cfg;
	normalized.source_fps = std::clamp(normalized.source_fps, 1.0, 240.0);
	normalized.target_fps = (normalized.target_fps > 0.0)
	                            ? std::clamp(normalized.target_fps, 1.0, 240.0)
	                            : 0.0;
	if (normalized.fg_multiplier != 0) {
		normalized.fg_multiplier = std::clamp(normalized.fg_multiplier, 2, 20);
	}
	normalized.fg_flow_scale = std::clamp(normalized.fg_flow_scale, 25, 100);
	normalized.sharpness = std::clamp(normalized.sharpness, 1, 10);
	normalized.scale_factor = std::clamp(normalized.scale_factor, 1.0f, 4.0f);
	if (normalized.scaling_type == ScalingType::Off) {
		normalized.scale_factor = 1.0f;
	}

	const uint32_t out_w = std::max(
	    1u, static_cast<uint32_t>(std::lround(static_cast<double>(input_width) * normalized.scale_factor)));
	const uint32_t out_h = std::max(
	    1u, static_cast<uint32_t>(std::lround(static_cast<double>(input_height) * normalized.scale_factor)));

	device_ = device;
	context_ = context;
	input_width_ = input_width;
	input_height_ = input_height;
	output_width_ = out_w;
	output_height_ = out_h;
	cfg_ = normalized;

	has_probe_baseline_ = false;
	analyzed_frames_ = 0;
	duplicate_streak_ = 0;
	cadence_phase_ = 0.0;
	elapsed_since_new_frame_ = 0.0;
	smoothed_src_interval_ = 1.0 / std::max(1.0, cfg_.source_fps);
	target_frame_accum_ = 0.0;
	new_source_since_last_render_ = false;
	fixed_step_index_ = 0;
	snap_to_latest_ = false;
	prev_was_extreme_luma_ = false;
	prev_avg_luma_ = -1;
	last_phase_t_ = 1.0f;
	last_probe_nonzero_pixels_ = 0;

	if (!cfg_.fg_enabled && cfg_.scaling_type == ScalingType::Off) {
		ready_ = true;
		return true;
	}

	if (!LoadLosslessDll(cfg_.dll_path)) {
		return false;
	}
	QueryVendorId();

	if (!CreateD3D11Resources()) {
		return false;
	}

	D3D11StateGuard guard(context_);
	if (!CreatePipelineInstances()) {
		DestroyD3D11Resources();
		return false;
	}

	ready_ = true;
	return true;
}

void Bridge::UpdateDynamicConfig(const Config &cfg) {
	const double norm_target = (cfg.target_fps > 0.0) ? std::clamp(cfg.target_fps, 1.0, 240.0) : 0.0;
	const int32_t norm_mult = (cfg.fg_multiplier != 0) ? std::clamp(cfg.fg_multiplier, 2, 20) : 0;
	const bool mode_changed = (cfg_.cadence_mode != cfg.cadence_mode);
	const bool target_changed = (std::abs(cfg_.target_fps - norm_target) >= 1e-4);
	const bool mult_changed = (cfg_.fg_multiplier != norm_mult);
	cfg_.cadence_mode = cfg.cadence_mode;
	cfg_.source_fps = std::clamp(cfg.source_fps, 1.0, 240.0);
	cfg_.target_fps = norm_target;
	cfg_.fg_multiplier = norm_mult;
	cfg_.timestamp_tolerance = std::clamp(cfg.timestamp_tolerance, 0.01f, 0.50f);
	if (mode_changed || target_changed || mult_changed) {
		target_frame_accum_ = 0.0;
		fixed_step_index_ = 0;
		if (fn_apply_settings_) {
			ApplyGlobalSettings();
		}
	}
}

bool Bridge::DetectNewSourceFrame(ID3D11Texture2D *src_tex) {
	if (!src_tex || !probe_staging_tex_) return true;

	const uint32_t w = input_width_;
	const uint32_t h = input_height_;
	const uint32_t ys[4] = {
	    std::min(h - 1, h / 5),
	    std::min(h - 1, (2 * h) / 5),
	    std::min(h - 1, (3 * h) / 5),
	    std::min(h - 1, (4 * h) / 5),
	};

	for (uint32_t i = 0; i < 4; ++i) {
		D3D11_BOX box{};
		box.left = 0;
		box.top = ys[i];
		box.front = 0;
		box.right = w;
		box.bottom = ys[i] + 1;
		box.back = 1;
		context_->CopySubresourceRegion(probe_staging_tex_, 0, 0, i, 0, src_tex, 0, &box);
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context_->Map(probe_staging_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
		return true;
	}

	const size_t row_bytes = static_cast<size_t>(w) * 4;
	const size_t total_bytes = row_bytes * 4;
	const uint32_t total_pixels = w * 4u;
	bool changed = false;

	uint32_t nonzero_pixels = 0;
	uint32_t diff_pixels = 0;
	uint32_t near_black_pixels = 0;
	uint32_t near_white_pixels = 0;
	uint64_t luma_sum = 0;

	if (!has_probe_baseline_ || prev_probe_bytes_.size() != total_bytes) {
		prev_probe_bytes_.resize(total_bytes);
		for (uint32_t i = 0; i < 4; ++i) {
			const auto *src_row =
			    reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(i) * mapped.RowPitch;
			uint8_t *dst_row = prev_probe_bytes_.data() + static_cast<size_t>(i) * row_bytes;
			std::memcpy(dst_row, src_row, row_bytes);
			for (uint32_t x = 0; x < w; ++x) {
				const uint8_t r = src_row[x * 4 + 0];
				const uint8_t g = src_row[x * 4 + 1];
				const uint8_t b = src_row[x * 4 + 2];
				if ((r | g | b) != 0) ++nonzero_pixels;
				if (r <= 12 && g <= 12 && b <= 12) ++near_black_pixels;
				if (r >= 243 && g >= 243 && b >= 243) ++near_white_pixels;
				luma_sum += (static_cast<uint32_t>(r) + 2u * static_cast<uint32_t>(g) + static_cast<uint32_t>(b)) >> 2;
			}
		}
		has_probe_baseline_ = true;
		changed = true;
	} else {
		for (uint32_t i = 0; i < 4; ++i) {
			const auto *src_row =
			    reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(i) * mapped.RowPitch;
			uint8_t *dst_row = prev_probe_bytes_.data() + static_cast<size_t>(i) * row_bytes;
			const bool row_changed = (std::memcmp(dst_row, src_row, row_bytes) != 0);
			if (row_changed) {
				changed = true;
			}
			for (uint32_t x = 0; x < w; ++x) {
				const int r = src_row[x * 4 + 0];
				const int g = src_row[x * 4 + 1];
				const int b = src_row[x * 4 + 2];
				if ((r | g | b) != 0) ++nonzero_pixels;
				if (r <= 12 && g <= 12 && b <= 12) ++near_black_pixels;
				if (r >= 243 && g >= 243 && b >= 243) ++near_white_pixels;
				luma_sum += static_cast<uint32_t>((r + 2 * g + b) >> 2);
				if (row_changed) {
					const int pr = dst_row[x * 4 + 0];
					const int pg = dst_row[x * 4 + 1];
					const int pb = dst_row[x * 4 + 2];
					if (std::abs(r - pr) + std::abs(g - pg) + std::abs(b - pb) > 96) {
						++diff_pixels;
					}
				}
			}
			if (row_changed) {
				std::memcpy(dst_row, src_row, row_bytes);
			}
		}
	}

	context_->Unmap(probe_staging_tex_, 0);
	last_probe_nonzero_pixels_ = nonzero_pixels;

	if (changed) {
		const int32_t cur_avg_luma =
		    (total_pixels > 0) ? static_cast<int32_t>(luma_sum / total_pixels) : 0;
		const bool cur_extreme_luma =
		    (total_pixels > 0) &&
		    ((static_cast<uint64_t>(near_black_pixels) * 100u >= static_cast<uint64_t>(total_pixels) * 92u) ||
		     (static_cast<uint64_t>(near_white_pixels) * 100u >= static_cast<uint64_t>(total_pixels) * 92u));
		const bool large_area_diff =
		    (total_pixels > 0) &&
		    (static_cast<uint64_t>(diff_pixels) * 100u >= static_cast<uint64_t>(total_pixels) * 65u);
		const bool large_luma_jump =
		    (prev_avg_luma_ >= 0) && (std::abs(cur_avg_luma - prev_avg_luma_) >= 45);
		const bool extreme_luma_transition = cur_extreme_luma || prev_was_extreme_luma_;

		snap_to_latest_ =
		    (analyzed_frames_ == 0) || large_area_diff || large_luma_jump || extreme_luma_transition;
		prev_avg_luma_ = cur_avg_luma;
		prev_was_extreme_luma_ = cur_extreme_luma;
	}

	return changed;
}

bool Bridge::PushFrame(ID3D11Texture2D *src_tex) {
	if (!ready_ || !src_tex) return false;

	context_->CopyResource(input_copy_tex_, src_tex);

	if (lsfg3_) {
		D3D11StateGuard guard(context_);
		auto push_fn = reinterpret_cast<Lsfg3PushFrameFn>(fn_lsfg3_push_frame_);
		auto analyze_fn = reinterpret_cast<Lsfg3AnalyzeFrameFn>(fn_lsfg3_analyze_frame_);
		push_fn(lsfg3_, input_copy_srv_);
		analyze_fn(lsfg3_);
		++analyzed_frames_;
	}
	return true;
}

bool Bridge::RunScalingEffect(ID3D11ShaderResourceView *input_srv, ID3D11Texture2D **out_tex) {
	if (!scaling_effect_ || !input_srv) return false;

	void **vt = *reinterpret_cast<void ***>(scaling_effect_);
	auto render_fn = reinterpret_cast<EffectRenderFn>(vt[4]);
	render_fn(scaling_effect_, input_srv);

	*out_tex = output_tex_;
	return true;
}

bool Bridge::RenderAtPhase(float t, ID3D11Texture2D **out_tex) {
	if (!ready_ || !out_tex) return false;
	t = std::clamp(t, 0.0f, 1.0f);
	last_phase_t_ = t;

	D3D11StateGuard guard(context_);

	ID3D11ShaderResourceView *active_srv = input_copy_srv_;
	ID3D11Texture2D *borrowed_fg_tex = nullptr;

	if (lsfg3_) {
		if (analyzed_frames_ < 2) {
			active_srv = input_copy_srv_;
			borrowed_fg_tex = input_copy_tex_;
		} else {
			ID3D11ShaderResourceView *interp_srv = nullptr;
			auto interp_fn = reinterpret_cast<Lsfg3InterpolateFn>(fn_lsfg3_interpolate_);
			interp_fn(lsfg3_, &interp_srv, t, cfg_.timestamp_tolerance);
			if (interp_srv) {
				active_srv = interp_srv;
			}
		}
	}

	if (scaling_effect_) {
		return RunScalingEffect(active_srv, out_tex);
	}

	if (borrowed_fg_tex) {
		context_->CopyResource(output_tex_, borrowed_fg_tex);
		*out_tex = output_tex_;
		return true;
	}

	if (active_srv == input_copy_srv_) {
		context_->CopyResource(output_tex_, input_copy_tex_);
		*out_tex = output_tex_;
		return true;
	}

	ID3D11Resource *res = nullptr;
	active_srv->GetResource(&res);
	if (res) {
		ID3D11Texture2D *tex = nullptr;
		if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) &&
		    tex) {
			context_->CopyResource(output_tex_, tex);
			tex->Release();
			res->Release();
			*out_tex = output_tex_;
			return true;
		}
		res->Release();
	}

	context_->CopyResource(output_tex_, input_copy_tex_);
	*out_tex = output_tex_;
	return true;
}

bool Bridge::ProcessTick(ID3D11Texture2D *src_tex, float dt_seconds, double canvas_fps,
                         ID3D11Texture2D **out_tex) {
	if (!ready_ || !src_tex || !out_tex) return false;

	if (!cfg_.fg_enabled && cfg_.scaling_type == ScalingType::Off) {
		*out_tex = src_tex;
		return true;
	}

	if (!cfg_.fg_enabled) {
		context_->CopyResource(input_copy_tex_, src_tex);
		D3D11StateGuard guard(context_);
		return RunScalingEffect(input_copy_srv_, out_tex);
	}

	const double safe_canvas_fps = (canvas_fps > 1.0) ? canvas_fps : 30.0;
	const double safe_dt =
	    (dt_seconds > 0.0001f && dt_seconds < 0.25f) ? static_cast<double>(dt_seconds)
	                                                 : (1.0 / safe_canvas_fps);
	const double effective_target_fps = (cfg_.target_fps > 0.0) ? cfg_.target_fps : safe_canvas_fps;

	const bool is_new = DetectNewSourceFrame(src_tex);
	if (is_new) {
		const bool was_long_pause = (elapsed_since_new_frame_ > 0.10);
		if (analyzed_frames_ > 0 && elapsed_since_new_frame_ >= 0.005 && !was_long_pause) {
			smoothed_src_interval_ = 0.85 * smoothed_src_interval_ + 0.15 * elapsed_since_new_frame_;
		}
		if (was_long_pause) {
			snap_to_latest_ = true;
		}
		elapsed_since_new_frame_ = 0.0;
		duplicate_streak_ = 0;
		fixed_step_index_ = 0;
		PushFrame(src_tex);
		new_source_since_last_render_ = true;
	} else {
		elapsed_since_new_frame_ += safe_dt;
		++duplicate_streak_;
	}

	if (cfg_.cadence_mode == CadenceMode::AdaptiveTimestamp &&
	    effective_target_fps < safe_canvas_fps * 0.98 &&
	    analyzed_frames_ > 1 &&
	    !snap_to_latest_) {
		target_frame_accum_ += safe_dt * effective_target_fps;
		if (target_frame_accum_ < 1.0) {
			*out_tex = output_tex_;
			return true;
		}
		target_frame_accum_ = std::fmod(target_frame_accum_, 1.0);
	}

	const bool step_has_new = new_source_since_last_render_;
	new_source_since_last_render_ = false;

	float phase_t = 1.0f;
	if (analyzed_frames_ < 2 || snap_to_latest_) {
		cadence_phase_ = 0.0;
		phase_t = 1.0f;
	} else if (cfg_.cadence_mode == CadenceMode::FixedCadence) {
		if (cfg_.fg_multiplier >= 2) {
			const uint32_t mult = static_cast<uint32_t>(std::clamp(cfg_.fg_multiplier, 2, 20));
			if (step_has_new) {
				fixed_step_index_ = 1;
			} else if (fixed_step_index_ < mult) {
				++fixed_step_index_;
			}
			phase_t = static_cast<float>(std::min(fixed_step_index_, mult)) / static_cast<float>(mult);
		} else {
			const double ratio = std::clamp(cfg_.source_fps / effective_target_fps, 0.05, 1.0);
			if (step_has_new) {
				const double next_phase = cadence_phase_ + ratio;
				if (next_phase >= 1.0) {
					cadence_phase_ = std::fmod(next_phase, 1.0);
				} else {
					// Early source frame due to capture jitter: start cleanly at 0.0 of new pair
					cadence_phase_ = 0.0;
				}
				phase_t = static_cast<float>(cadence_phase_);
			} else if (duplicate_streak_ <= 1) {
				const double next_phase = cadence_phase_ + ratio;
				if (next_phase < 1.0) {
					cadence_phase_ = next_phase;
					phase_t = static_cast<float>(cadence_phase_);
				} else {
					// Late source frame by 1 tick: hold near end of current pair until next PushFrame
					cadence_phase_ = 0.99;
					phase_t = 1.0f;
				}
			} else {
				// Static scene (>1 duplicate tick): hold latest frame cleanly to avoid static wobble
				cadence_phase_ = 0.0;
				phase_t = 1.0f;
			}
		}
	} else {
		const double interval = std::clamp(smoothed_src_interval_, 0.005, 0.10);
		phase_t = static_cast<float>(std::clamp(elapsed_since_new_frame_ / interval, 0.0, 1.0));
	}

	return RenderAtPhase(phase_t, out_tex);
}

} // namespace lsfg
