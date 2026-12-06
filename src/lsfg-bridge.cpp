#include "lsfg-bridge.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <map>
#include <tuple>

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

std::string WideToUtf8(const wchar_t *wstr) {
	if (!wstr || !*wstr) return "";
	const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
	if (needed <= 1) return "";
	std::string out(static_cast<size_t>(needed - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
	return out;
}

uint64_t PackLuid(LUID luid) {
	return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) |
	       static_cast<uint64_t>(luid.LowPart);
}

std::string FormatAdapterId(uint32_t vendor_id, uint32_t device_id, uint32_t subsys_id, uint32_t ordinal) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%04X:%04X:%08X:%u", vendor_id, device_id, subsys_id, ordinal);
	return buf;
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

std::vector<GpuAdapterInfo> EnumerateHardwareGpus() {
	std::vector<GpuAdapterInfo> result;
	IDXGIFactory1 *factory = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || !factory) {
		return result;
	}

	std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> ordinals;
	IDXGIAdapter1 *adapter = nullptr;
	for (UINT idx = 0; factory->EnumAdapters1(idx, &adapter) != DXGI_ERROR_NOT_FOUND; ++idx) {
		if (!adapter) continue;
		DXGI_ADAPTER_DESC1 desc{};
		if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
			const auto key = std::make_tuple(desc.VendorId, desc.DeviceId, desc.SubSysId);
			const uint32_t ordinal = ordinals[key]++;
			GpuAdapterInfo info{};
			info.vendor_id = desc.VendorId;
			info.device_id = desc.DeviceId;
			info.subsys_id = desc.SubSysId;
			info.ordinal = ordinal;
			info.id = FormatAdapterId(desc.VendorId, desc.DeviceId, desc.SubSysId, ordinal);
			info.name = WideToUtf8(desc.Description);
			info.luid = PackLuid(desc.AdapterLuid);
			info.vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
			result.push_back(std::move(info));
		}
		adapter->Release();
		adapter = nullptr;
	}

	factory->Release();
	return result;
}

bool QueryDeviceAdapterInfo(ID3D11Device *device, GpuAdapterInfo &out_info) {
	out_info = GpuAdapterInfo{};
	if (!device) return false;

	IDXGIDevice *dxgi_dev = nullptr;
	if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_dev))) || !dxgi_dev) {
		return false;
	}
	IDXGIAdapter *adapter = nullptr;
	bool ok = false;
	if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(adapter->GetDesc(&desc))) {
			const uint64_t luid = PackLuid(desc.AdapterLuid);
			for (const auto &gpu : EnumerateHardwareGpus()) {
				if (gpu.luid == luid) {
					out_info = gpu;
					ok = true;
					break;
				}
			}
			if (!ok) {
				out_info.vendor_id = desc.VendorId;
				out_info.device_id = desc.DeviceId;
				out_info.subsys_id = desc.SubSysId;
				out_info.ordinal = 0;
				out_info.id = FormatAdapterId(desc.VendorId, desc.DeviceId, desc.SubSysId, 0);
				out_info.name = WideToUtf8(desc.Description);
				out_info.luid = luid;
				out_info.vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
				ok = true;
			}
		}
		adapter->Release();
	}
	dxgi_dev->Release();
	return ok;
}

const char *TransferModeName(TransferMode mode) {
	switch (mode) {
	case TransferMode::SameGpuZeroCopy:
		return "Zero-Copy";
	case TransferMode::CrossGpuShared:
		return "Cross-GPU Shared";
	case TransferMode::CrossGpuStaging:
		return "Cross-GPU Staging";
	default:
		return "Unknown";
	}
}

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
	StopAsyncWorker();
	DestroyPipelineInstances();
	DestroyD3D11Resources();
	ReleaseComputeDevice();
	UnloadLosslessDll();
	obs_device_ = nullptr;
	obs_ctx_ = nullptr;
	vendor_id_ = 0;
	compute_gpu_name_.clear();
	transfer_mode_ = TransferMode::SameGpuZeroCopy;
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

void Bridge::ReleaseComputeDevice() {
	if (owns_compute_device_) {
		SafeRelease(compute_ctx_);
		SafeRelease(compute_device_);
	} else {
		compute_ctx_ = nullptr;
		compute_device_ = nullptr;
	}
	owns_compute_device_ = false;
}

bool Bridge::SelectComputeDevice() {
	ReleaseComputeDevice();

	GpuAdapterInfo obs_info{};
	QueryDeviceAdapterInfo(obs_device_, obs_info);

	compute_device_ = obs_device_;
	compute_ctx_ = obs_ctx_;
	owns_compute_device_ = false;
	vendor_id_ = obs_info.vendor_id;
	compute_gpu_name_ = obs_info.name.empty() ? "OBS GPU" : obs_info.name;
	transfer_mode_ = TransferMode::SameGpuZeroCopy;

	if (cfg_.compute_gpu_id.empty() || cfg_.compute_gpu_id == "auto") {
		return true;
	}

	IDXGIFactory1 *factory = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || !factory) {
		return true;
	}

	IDXGIAdapter1 *target_adapter = nullptr;
	DXGI_ADAPTER_DESC1 target_desc{};
	std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> ordinals;
	IDXGIAdapter1 *adapter = nullptr;

	for (UINT idx = 0; factory->EnumAdapters1(idx, &adapter) != DXGI_ERROR_NOT_FOUND; ++idx) {
		if (!adapter) continue;
		DXGI_ADAPTER_DESC1 desc{};
		if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
			const auto key = std::make_tuple(desc.VendorId, desc.DeviceId, desc.SubSysId);
			const uint32_t ordinal = ordinals[key]++;
			const std::string id = FormatAdapterId(desc.VendorId, desc.DeviceId, desc.SubSysId, ordinal);
			if (id == cfg_.compute_gpu_id) {
				target_adapter = adapter;
				target_desc = desc;
				adapter = nullptr;
				break;
			}
		}
		adapter->Release();
		adapter = nullptr;
	}
	factory->Release();

	if (!target_adapter) {
		compute_gpu_name_ += " (fallback)";
		return true;
	}

	const uint64_t target_luid = PackLuid(target_desc.AdapterLuid);
	if (obs_info.luid != 0 && target_luid == obs_info.luid) {
		target_adapter->Release();
		return true;
	}

	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	ID3D11Device *new_dev = nullptr;
	ID3D11DeviceContext *new_ctx = nullptr;
	const HRESULT hr = D3D11CreateDevice(target_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
	                                     levels, 2, D3D11_SDK_VERSION, &new_dev, nullptr, &new_ctx);
	target_adapter->Release();

	if (FAILED(hr) || !new_dev || !new_ctx) {
		SafeRelease(new_ctx);
		SafeRelease(new_dev);
		char buf[192];
		std::snprintf(buf, sizeof(buf),
		              "Failed to create D3D11 device on selected GPU '%s' (HRESULT 0x%08X)",
		              WideToUtf8(target_desc.Description).c_str(), static_cast<uint32_t>(hr));
		last_error_ = buf;
		return false;
	}

	compute_device_ = new_dev;
	compute_ctx_ = new_ctx;
	owns_compute_device_ = true;
	vendor_id_ = target_desc.VendorId;
	compute_gpu_name_ = WideToUtf8(target_desc.Description);
	return true;
}

bool Bridge::QueryVendorId() {
	vendor_id_ = 0;
	ID3D11Device *dev = compute_device_ ? compute_device_ : obs_device_;
	if (!dev) return false;
	GpuAdapterInfo info{};
	if (QueryDeviceAdapterInfo(dev, info)) {
		vendor_id_ = info.vendor_id;
		return true;
	}
	return false;
}

bool Bridge::CreateD3D11Resources() {
	DestroyD3D11Resources();
	if (!obs_device_ || !compute_device_ || input_width_ == 0 || input_height_ == 0 ||
	    output_width_ == 0 || output_height_ == 0) {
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

	if (FAILED(compute_device_->CreateTexture2D(&in_desc, nullptr, &input_copy_tex_))) {
		last_error_ = "Failed to create input_copy_tex_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(compute_device_->CreateShaderResourceView(input_copy_tex_, nullptr, &input_copy_srv_))) {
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

	if (FAILED(compute_device_->CreateTexture2D(&out_desc, nullptr, &output_tex_))) {
		last_error_ = "Failed to create output_tex_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(compute_device_->CreateUnorderedAccessView(output_tex_, nullptr, &output_uav_))) {
		last_error_ = "Failed to create output_uav_";
		DestroyD3D11Resources();
		return false;
	}
	if (FAILED(compute_device_->CreateShaderResourceView(output_tex_, nullptr, &output_srv_))) {
		last_error_ = "Failed to create output_srv_";
		DestroyD3D11Resources();
		return false;
	}

	// Probe runs on OBS host GPU so duplicate frames skip cross-GPU input upload
	D3D11_TEXTURE2D_DESC probe_desc{};
	probe_desc.Width = input_width_;
	probe_desc.Height = 4;
	probe_desc.MipLevels = 1;
	probe_desc.ArraySize = 1;
	probe_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	probe_desc.SampleDesc.Count = 1;
	probe_desc.Usage = D3D11_USAGE_STAGING;
	probe_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(obs_device_->CreateTexture2D(&probe_desc, nullptr, &probe_staging_tex_))) {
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
	if (FAILED(compute_device_->CreateSamplerState(&samp, &point_sampler_))) {
		last_error_ = "Failed to create point_sampler_";
		DestroyD3D11Resources();
		return false;
	}

	samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	if (FAILED(compute_device_->CreateSamplerState(&samp, &linear_sampler_))) {
		last_error_ = "Failed to create linear_sampler_";
		DestroyD3D11Resources();
		return false;
	}

	if (owns_compute_device_) {
		if (!CreateCrossGpuResources()) {
			DestroyD3D11Resources();
			return false;
		}
	} else {
		transfer_mode_ = TransferMode::SameGpuZeroCopy;
	}

	return true;
}

void Bridge::DestroyCrossGpuResources() {
	SafeRelease(out_staging_compute_tex_);
	SafeRelease(in_staging_obs_tex_);
	SafeRelease(out_mutex_obs_);
	SafeRelease(out_mutex_compute_);
	SafeRelease(in_mutex_compute_);
	SafeRelease(in_mutex_obs_);
	SafeRelease(out_shared_obs_tex_);
	SafeRelease(out_shared_compute_tex_);
	SafeRelease(in_shared_compute_tex_);
	SafeRelease(in_shared_obs_tex_);
	SafeRelease(obs_output_tex_);
}

bool Bridge::TryCreateCrossGpuSharedResources() {
	ID3D11Device1 *obs_dev1 = nullptr;
	ID3D11Device1 *comp_dev1 = nullptr;
	if (FAILED(obs_device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void **>(&obs_dev1))) ||
	    !obs_dev1) {
		return false;
	}
	if (FAILED(compute_device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void **>(&comp_dev1))) ||
	    !comp_dev1) {
		obs_dev1->Release();
		return false;
	}

	auto create_shared_pair = [](ID3D11Device *src_dev, ID3D11Device1 *dst_dev1,
	                             uint32_t w, uint32_t h,
	                             ID3D11Texture2D **out_src_tex, ID3D11Texture2D **out_dst_tex,
	                             IDXGIKeyedMutex **out_src_mutex, IDXGIKeyedMutex **out_dst_mutex) -> bool {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = w;
		desc.Height = h;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

		if (FAILED(src_dev->CreateTexture2D(&desc, nullptr, out_src_tex)) || !*out_src_tex) {
			return false;
		}

		IDXGIResource1 *res1 = nullptr;
		if (FAILED((*out_src_tex)->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void **>(&res1))) ||
		    !res1) {
			return false;
		}
		HANDLE handle = nullptr;
		const HRESULT hr_sh =
		    res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
		                             nullptr, &handle);
		res1->Release();
		if (FAILED(hr_sh) || !handle) {
			return false;
		}

		const HRESULT hr_open =
		    dst_dev1->OpenSharedResource1(handle, __uuidof(ID3D11Texture2D),
		                                  reinterpret_cast<void **>(out_dst_tex));
		CloseHandle(handle);
		if (FAILED(hr_open) || !*out_dst_tex) {
			return false;
		}

		if (FAILED((*out_src_tex)->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void **>(out_src_mutex))) ||
		    !*out_src_mutex) {
			return false;
		}
		if (FAILED((*out_dst_tex)->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void **>(out_dst_mutex))) ||
		    !*out_dst_mutex) {
			return false;
		}
		return true;
	};

	const bool in_ok = create_shared_pair(obs_device_, comp_dev1, input_width_, input_height_,
	                                      &in_shared_obs_tex_, &in_shared_compute_tex_,
	                                      &in_mutex_obs_, &in_mutex_compute_);
	const bool out_ok = in_ok && create_shared_pair(compute_device_, obs_dev1, output_width_, output_height_,
	                                                &out_shared_compute_tex_, &out_shared_obs_tex_,
	                                                &out_mutex_compute_, &out_mutex_obs_);
	comp_dev1->Release();
	obs_dev1->Release();

	if (!in_ok || !out_ok) {
		return false;
	}

	// Verify cross-adapter keyed mutex handshake succeeds before committing to Shared mode
	auto probe_mutex_pair = [](IDXGIKeyedMutex *m_a, ID3D11DeviceContext *ctx_a,
	                           IDXGIKeyedMutex *m_b, ID3D11DeviceContext *ctx_b) -> bool {
		if (m_a->AcquireSync(0, 200) != S_OK) return false;
		m_a->ReleaseSync(1);
		ctx_a->Flush();
		if (m_b->AcquireSync(1, 200) != S_OK) return false;
		m_b->ReleaseSync(0);
		ctx_b->Flush();
		return true;
	};

	if (!probe_mutex_pair(in_mutex_obs_, obs_ctx_, in_mutex_compute_, compute_ctx_) ||
	    !probe_mutex_pair(out_mutex_compute_, compute_ctx_, out_mutex_obs_, obs_ctx_)) {
		return false;
	}

	return true;
}

bool Bridge::CreateCrossGpuResources() {
	DestroyCrossGpuResources();

	D3D11_TEXTURE2D_DESC obs_out_desc{};
	obs_out_desc.Width = output_width_;
	obs_out_desc.Height = output_height_;
	obs_out_desc.MipLevels = 1;
	obs_out_desc.ArraySize = 1;
	obs_out_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	obs_out_desc.SampleDesc.Count = 1;
	obs_out_desc.Usage = D3D11_USAGE_DEFAULT;
	obs_out_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	if (FAILED(obs_device_->CreateTexture2D(&obs_out_desc, nullptr, &obs_output_tex_))) {
		last_error_ = "Failed to create obs_output_tex_ on OBS GPU";
		DestroyCrossGpuResources();
		return false;
	}

	if (TryCreateCrossGpuSharedResources()) {
		transfer_mode_ = TransferMode::CrossGpuShared;
		return true;
	}

	// Clean up partial shared resources before allocating staging fallback
	SafeRelease(out_mutex_obs_);
	SafeRelease(out_mutex_compute_);
	SafeRelease(in_mutex_compute_);
	SafeRelease(in_mutex_obs_);
	SafeRelease(out_shared_obs_tex_);
	SafeRelease(out_shared_compute_tex_);
	SafeRelease(in_shared_compute_tex_);
	SafeRelease(in_shared_obs_tex_);

	D3D11_TEXTURE2D_DESC in_st{};
	in_st.Width = input_width_;
	in_st.Height = input_height_;
	in_st.MipLevels = 1;
	in_st.ArraySize = 1;
	in_st.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	in_st.SampleDesc.Count = 1;
	in_st.Usage = D3D11_USAGE_STAGING;
	in_st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(obs_device_->CreateTexture2D(&in_st, nullptr, &in_staging_obs_tex_))) {
		last_error_ = "Failed to create cross-GPU input staging texture";
		DestroyCrossGpuResources();
		return false;
	}

	D3D11_TEXTURE2D_DESC out_st{};
	out_st.Width = output_width_;
	out_st.Height = output_height_;
	out_st.MipLevels = 1;
	out_st.ArraySize = 1;
	out_st.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	out_st.SampleDesc.Count = 1;
	out_st.Usage = D3D11_USAGE_STAGING;
	out_st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(compute_device_->CreateTexture2D(&out_st, nullptr, &out_staging_compute_tex_))) {
		last_error_ = "Failed to create cross-GPU output staging texture";
		DestroyCrossGpuResources();
		return false;
	}

	transfer_mode_ = TransferMode::CrossGpuStaging;
	return true;
}

void Bridge::DestroyD3D11Resources() {
	DestroyCrossGpuResources();
	SafeRelease(linear_sampler_);
	SafeRelease(point_sampler_);
	SafeRelease(probe_staging_tex_);
	SafeRelease(output_srv_);
	SafeRelease(output_uav_);
	SafeRelease(output_tex_);
	SafeRelease(input_copy_srv_);
	SafeRelease(input_copy_tex_);
}

bool Bridge::UploadSourceToCompute(ID3D11Texture2D *src_tex) {
	if (!src_tex || !input_copy_tex_) return false;
	if (!owns_compute_device_) {
		obs_ctx_->CopyResource(input_copy_tex_, src_tex);
		return true;
	}

	if (transfer_mode_ == TransferMode::CrossGpuShared) {
		if (in_mutex_obs_->AcquireSync(0, 1000) != S_OK) {
			last_error_ = "Cross-GPU input upload AcquireSync(obs) failed or timed out";
			return false;
		}
		obs_ctx_->CopyResource(in_shared_obs_tex_, src_tex);
		in_mutex_obs_->ReleaseSync(1);
		obs_ctx_->Flush();

		if (in_mutex_compute_->AcquireSync(1, 1000) != S_OK) {
			last_error_ = "Cross-GPU input upload AcquireSync(compute) failed or timed out";
			return false;
		}
		compute_ctx_->CopyResource(input_copy_tex_, in_shared_compute_tex_);
		in_mutex_compute_->ReleaseSync(0);
		compute_ctx_->Flush();
		return true;
	}

	obs_ctx_->CopyResource(in_staging_obs_tex_, src_tex);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(obs_ctx_->Map(in_staging_obs_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
		last_error_ = "Cross-GPU input staging Map failed";
		return false;
	}
	compute_ctx_->UpdateSubresource(input_copy_tex_, 0, nullptr, mapped.pData, mapped.RowPitch, 0);
	obs_ctx_->Unmap(in_staging_obs_tex_, 0);
	return true;
}

bool Bridge::DownloadComputeToObs(ID3D11Texture2D *compute_tex) {
	if (!owns_compute_device_) return true;
	if (!compute_tex || !obs_output_tex_) return false;

	if (transfer_mode_ == TransferMode::CrossGpuShared) {
		if (out_mutex_compute_->AcquireSync(0, 1000) != S_OK) {
			last_error_ = "Cross-GPU output download AcquireSync(compute) failed or timed out";
			return false;
		}
		compute_ctx_->CopyResource(out_shared_compute_tex_, compute_tex);
		out_mutex_compute_->ReleaseSync(1);
		compute_ctx_->Flush();

		if (out_mutex_obs_->AcquireSync(1, 1000) != S_OK) {
			last_error_ = "Cross-GPU output download AcquireSync(obs) failed or timed out";
			return false;
		}
		obs_ctx_->CopyResource(obs_output_tex_, out_shared_obs_tex_);
		out_mutex_obs_->ReleaseSync(0);
		obs_ctx_->Flush();
		return true;
	}

	compute_ctx_->CopyResource(out_staging_compute_tex_, compute_tex);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(compute_ctx_->Map(out_staging_compute_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
		last_error_ = "Cross-GPU output staging Map failed";
		return false;
	}
	obs_ctx_->UpdateSubresource(obs_output_tex_, 0, nullptr, mapped.pData, mapped.RowPitch, 0);
	compute_ctx_->Unmap(out_staging_compute_tex_, 0);
	return true;
}

void Bridge::ApplyGlobalSettings() {
	Config snap{};
	if (worker_running_) {
		std::lock_guard<std::mutex> lock(async_mutex_);
		snap = cfg_;
	} else {
		snap = cfg_;
	}
	auto apply = reinterpret_cast<ApplySettingsFn>(fn_apply_settings_);
	const int scaling_type = static_cast<int>(snap.scaling_type);
	const int fg_type = snap.fg_enabled ? 1 : 0; // 1 = LSFG3
	const int fg_size = snap.fg_perf_mode ? 1 : 0;
	const int fg_mode = (snap.cadence_mode == CadenceMode::AdaptiveTimestamp) ? 1 : 0;
	const float fg_target = (snap.target_fps > 0.0) ? static_cast<float>(snap.target_fps) : 60.0f;
	const float fg_mult = (snap.fg_multiplier >= 2) ? static_cast<float>(std::clamp(snap.fg_multiplier, 2, 20)) : 2.0f;

	apply(
	    /*scalingMode=*/1, // Custom
	    /*scalingFitMode=*/0,
	    /*scalingType=*/scaling_type,
	    /*scalingSubtype=*/snap.scaling_subtype,
	    /*scaleFactor=*/snap.scale_factor,
	    /*resizeBeforeScale=*/false,
	    /*sharpness=*/std::clamp(snap.sharpness, 1, 10),
	    /*vrs=*/snap.anime4k_vrs,
	    /*frameGenerationType=*/fg_type,
	    /*frameGenerationSize=*/fg_size,
	    /*frameGenerationMode=*/fg_mode,
	    /*frameGenerationMultiplier=*/fg_mult,
	    /*frameGenerationTarget=*/fg_target,
	    /*frameGenerationFlowScale=*/std::clamp(snap.fg_flow_scale, 25, 100),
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
		*reinterpret_cast<ID3D11Device **>(p + 0x50) = compute_device_;
		*reinterpret_cast<ID3D11DeviceContext **>(p + 0x58) = compute_ctx_;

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
		*reinterpret_cast<ID3D11Device **>(e + 0x10) = compute_device_;
		*reinterpret_cast<ID3D11DeviceContext **>(e + 0x18) = compute_ctx_;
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

	StopAsyncWorker();
	DestroyPipelineInstances();
	DestroyD3D11Resources();
	ReleaseComputeDevice();

	obs_device_ = device;
	obs_ctx_ = context;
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
	compute_gpu_name_.clear();
	transfer_mode_ = TransferMode::SameGpuZeroCopy;

	if (!cfg_.fg_enabled && cfg_.scaling_type == ScalingType::Off) {
		ready_ = true;
		return true;
	}

	if (!LoadLosslessDll(cfg_.dll_path)) {
		return false;
	}
	if (!SelectComputeDevice()) {
		return false;
	}
	QueryVendorId();

	if (!CreateD3D11Resources()) {
		ReleaseComputeDevice();
		return false;
	}

	D3D11StateGuard guard(compute_ctx_);
	if (!CreatePipelineInstances()) {
		DestroyD3D11Resources();
		ReleaseComputeDevice();
		return false;
	}

	if (owns_compute_device_ && cfg_.async_cross_gpu) {
		StartAsyncWorker();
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

	if (worker_running_) {
		{
			std::lock_guard<std::mutex> lock(async_mutex_);
			cfg_.cadence_mode = cfg.cadence_mode;
			cfg_.source_fps = std::clamp(cfg.source_fps, 1.0, 240.0);
			cfg_.target_fps = norm_target;
			cfg_.fg_multiplier = norm_mult;
			cfg_.timestamp_tolerance = std::clamp(cfg.timestamp_tolerance, 0.01f, 0.50f);
			if (mode_changed || target_changed || mult_changed) {
				pending_apply_settings_ = true;
			}
		}
		if (mode_changed || target_changed || mult_changed) {
			target_frame_accum_ = 0.0;
			fixed_step_index_ = 0;
			worker_cv_.notify_one();
		}
		return;
	}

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
		obs_ctx_->CopySubresourceRegion(probe_staging_tex_, 0, 0, i, 0, src_tex, 0, &box);
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(obs_ctx_->Map(probe_staging_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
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

	obs_ctx_->Unmap(probe_staging_tex_, 0);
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

		const uint64_t known_frames = worker_running_ ? submitted_source_frames_ : analyzed_frames_;
		snap_to_latest_ =
		    (known_frames == 0) || large_area_diff || large_luma_jump || extreme_luma_transition;
		prev_avg_luma_ = cur_avg_luma;
		prev_was_extreme_luma_ = cur_extreme_luma;
	}

	return changed;
}

bool Bridge::PushFrame(ID3D11Texture2D *src_tex) {
	if (!ready_ || !src_tex) return false;
	if (worker_running_) {
		last_error_ = "PushFrame requires synchronous mode; use ProcessTick for async cross-GPU";
		return false;
	}

	if (!UploadSourceToCompute(src_tex)) {
		return false;
	}

	if (lsfg3_) {
		D3D11StateGuard guard(compute_ctx_);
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
	if (worker_running_) {
		last_error_ = "RenderAtPhase requires synchronous mode; use ProcessTick for async cross-GPU";
		return false;
	}
	t = std::clamp(t, 0.0f, 1.0f);
	last_phase_t_ = t;

	ID3D11Texture2D *compute_out = nullptr;
	{
		D3D11StateGuard guard(compute_ctx_);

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
			if (!RunScalingEffect(active_srv, &compute_out)) {
				return false;
			}
		} else if (borrowed_fg_tex) {
			compute_ctx_->CopyResource(output_tex_, borrowed_fg_tex);
			compute_out = output_tex_;
		} else if (active_srv == input_copy_srv_) {
			compute_ctx_->CopyResource(output_tex_, input_copy_tex_);
			compute_out = output_tex_;
		} else {
			ID3D11Resource *res = nullptr;
			active_srv->GetResource(&res);
			bool copied = false;
			if (res) {
				ID3D11Texture2D *tex = nullptr;
				if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) &&
				    tex) {
					compute_ctx_->CopyResource(output_tex_, tex);
					tex->Release();
					copied = true;
				}
				res->Release();
			}
			if (!copied) {
				compute_ctx_->CopyResource(output_tex_, input_copy_tex_);
			}
			compute_out = output_tex_;
		}
	}

	if (owns_compute_device_) {
		if (!DownloadComputeToObs(compute_out)) {
			return false;
		}
		*out_tex = obs_output_tex_;
		return true;
	}

	*out_tex = compute_out;
	return true;
}

void Bridge::StartAsyncWorker() {
	StopAsyncWorker();
	if (!owns_compute_device_) return;

	async_in_row_bytes_ = input_width_ * 4u;
	async_out_row_bytes_ = output_width_ * 4u;
	if (transfer_mode_ == TransferMode::CrossGpuStaging) {
		const size_t in_bytes = static_cast<size_t>(async_in_row_bytes_) * input_height_;
		const size_t out_bytes = static_cast<size_t>(async_out_row_bytes_) * output_height_;
		for (int i = 0; i < 3; ++i) {
			async_in_buf_[i].assign(in_bytes, 0);
			async_out_buf_[i].assign(out_bytes, 0);
		}
	}

	in_host_slot_ = 0;
	in_pending_slot_ = 1;
	in_worker_slot_ = 2;
	out_host_slot_ = 0;
	out_ready_slot_ = 1;
	out_worker_slot_ = 2;
	has_ready_output_ = false;
	shared_input_ready_ = false;
	shared_output_ready_ = false;
	has_pending_job_ = false;
	pending_has_new_input_ = false;
	pending_fg_enabled_ = cfg_.fg_enabled;
	pending_phase_t_ = 1.0f;
	pending_tolerance_ = cfg_.timestamp_tolerance;
	pending_apply_settings_ = false;
	has_ever_produced_output_ = false;
	submitted_source_frames_ = 0;
	worker_analyzed_frames_.store(0);
	completed_async_frames_.store(0);
	worker_stop_ = false;
	worker_running_ = true;

	worker_thread_ = std::thread(&Bridge::AsyncWorkerLoop, this);
}

void Bridge::StopAsyncWorker() {
	if (worker_running_) {
		{
			std::lock_guard<std::mutex> lock(async_mutex_);
			worker_stop_ = true;
		}
		worker_cv_.notify_all();
		host_cv_.notify_all();
		if (worker_thread_.joinable()) {
			worker_thread_.join();
		}
		worker_running_ = false;
	}
	for (int i = 0; i < 3; ++i) {
		async_in_buf_[i].clear();
		async_in_buf_[i].shrink_to_fit();
		async_out_buf_[i].clear();
		async_out_buf_[i].shrink_to_fit();
	}
	has_ready_output_ = false;
	shared_input_ready_ = false;
	shared_output_ready_ = false;
	has_pending_job_ = false;
	pending_has_new_input_ = false;
	pending_apply_settings_ = false;
}

bool Bridge::ExecuteComputeTickOnWorker(bool has_new_input, int input_slot, bool fg_enabled,
                                        float phase_t, float tolerance) {
	if (has_new_input) {
		if (transfer_mode_ == TransferMode::CrossGpuStaging) {
			compute_ctx_->UpdateSubresource(input_copy_tex_, 0, nullptr,
			                                async_in_buf_[input_slot].data(),
			                                async_in_row_bytes_, 0);
		} else if (transfer_mode_ == TransferMode::CrossGpuShared) {
			if (in_mutex_compute_->AcquireSync(1, 500) == S_OK) {
				compute_ctx_->CopyResource(input_copy_tex_, in_shared_compute_tex_);
				in_mutex_compute_->ReleaseSync(0);
				compute_ctx_->Flush();
			}
			std::lock_guard<std::mutex> lock(async_mutex_);
			shared_input_ready_ = false;
		}

		if (fg_enabled && lsfg3_) {
			D3D11StateGuard guard(compute_ctx_);
			auto push_fn = reinterpret_cast<Lsfg3PushFrameFn>(fn_lsfg3_push_frame_);
			auto analyze_fn = reinterpret_cast<Lsfg3AnalyzeFrameFn>(fn_lsfg3_analyze_frame_);
			push_fn(lsfg3_, input_copy_srv_);
			analyze_fn(lsfg3_);
			worker_analyzed_frames_.fetch_add(1);
		}
	}

	ID3D11Texture2D *compute_out = nullptr;
	{
		D3D11StateGuard guard(compute_ctx_);
		if (!fg_enabled) {
			if (!RunScalingEffect(input_copy_srv_, &compute_out)) {
				return false;
			}
		} else {
			ID3D11ShaderResourceView *active_srv = input_copy_srv_;
			ID3D11Texture2D *borrowed_fg_tex = nullptr;

			if (lsfg3_) {
				if (worker_analyzed_frames_.load() < 2) {
					active_srv = input_copy_srv_;
					borrowed_fg_tex = input_copy_tex_;
				} else {
					ID3D11ShaderResourceView *interp_srv = nullptr;
					auto interp_fn = reinterpret_cast<Lsfg3InterpolateFn>(fn_lsfg3_interpolate_);
					interp_fn(lsfg3_, &interp_srv, phase_t, tolerance);
					if (interp_srv) {
						active_srv = interp_srv;
					}
				}
			}

			if (scaling_effect_) {
				if (!RunScalingEffect(active_srv, &compute_out)) {
					return false;
				}
			} else if (borrowed_fg_tex) {
				compute_ctx_->CopyResource(output_tex_, borrowed_fg_tex);
				compute_out = output_tex_;
			} else if (active_srv == input_copy_srv_) {
				compute_ctx_->CopyResource(output_tex_, input_copy_tex_);
				compute_out = output_tex_;
			} else {
				ID3D11Resource *res = nullptr;
				active_srv->GetResource(&res);
				bool copied = false;
				if (res) {
					ID3D11Texture2D *tex = nullptr;
					if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))) &&
					    tex) {
						compute_ctx_->CopyResource(output_tex_, tex);
						tex->Release();
						copied = true;
					}
					res->Release();
				}
				if (!copied) {
					compute_ctx_->CopyResource(output_tex_, input_copy_tex_);
				}
				compute_out = output_tex_;
			}
		}
	}

	if (!compute_out) return false;

	if (transfer_mode_ == TransferMode::CrossGpuStaging) {
		compute_ctx_->CopyResource(out_staging_compute_tex_, compute_out);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(compute_ctx_->Map(out_staging_compute_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
			return false;
		}
		auto &dst_buf = async_out_buf_[out_worker_slot_];
		for (uint32_t y = 0; y < output_height_; ++y) {
			const auto *src_row =
			    reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
			uint8_t *dst_row = dst_buf.data() + static_cast<size_t>(y) * async_out_row_bytes_;
			std::memcpy(dst_row, src_row, async_out_row_bytes_);
		}
		compute_ctx_->Unmap(out_staging_compute_tex_, 0);
		{
			std::lock_guard<std::mutex> lock(async_mutex_);
			std::swap(out_worker_slot_, out_ready_slot_);
			has_ready_output_ = true;
			completed_async_frames_.fetch_add(1);
		}
		host_cv_.notify_all();
		return true;
	}

	if (out_mutex_compute_->AcquireSync(0, 500) != S_OK) {
		return false;
	}
	compute_ctx_->CopyResource(out_shared_compute_tex_, compute_out);
	out_mutex_compute_->ReleaseSync(1);
	compute_ctx_->Flush();
	{
		std::lock_guard<std::mutex> lock(async_mutex_);
		shared_output_ready_ = true;
		completed_async_frames_.fetch_add(1);
	}
	host_cv_.notify_all();
	return true;
}

void Bridge::AsyncWorkerLoop() {
	while (true) {
		bool do_apply = false;
		bool do_job = false;
		bool job_has_new = false;
		int job_input_slot = in_worker_slot_;
		bool job_fg = true;
		float job_t = 1.0f;
		float job_tol = 0.05f;

		{
			std::unique_lock<std::mutex> lock(async_mutex_);
			worker_cv_.wait(lock, [this]() {
				return worker_stop_ || has_pending_job_ || pending_apply_settings_;
			});
			if (worker_stop_) {
				break;
			}
			if (pending_apply_settings_) {
				pending_apply_settings_ = false;
				do_apply = true;
			}
			if (has_pending_job_) {
				has_pending_job_ = false;
				do_job = true;
				job_has_new = pending_has_new_input_;
				pending_has_new_input_ = false;
				if (job_has_new && transfer_mode_ == TransferMode::CrossGpuStaging) {
					std::swap(in_worker_slot_, in_pending_slot_);
					job_input_slot = in_worker_slot_;
				}
				job_fg = pending_fg_enabled_;
				job_t = pending_phase_t_;
				job_tol = pending_tolerance_;
			}
		}

		if (do_apply && fn_apply_settings_) {
			ApplyGlobalSettings();
		}
		if (do_job) {
			ExecuteComputeTickOnWorker(job_has_new, job_input_slot, job_fg, job_t, job_tol);
		}
	}
}

bool Bridge::PullAsyncOutputToObs() {
	if (transfer_mode_ == TransferMode::CrossGpuStaging) {
		{
			std::lock_guard<std::mutex> lock(async_mutex_);
			if (!has_ready_output_) {
				return false;
			}
			std::swap(out_host_slot_, out_ready_slot_);
			has_ready_output_ = false;
		}
		obs_ctx_->UpdateSubresource(obs_output_tex_, 0, nullptr,
		                            async_out_buf_[out_host_slot_].data(),
		                            async_out_row_bytes_, 0);
		has_ever_produced_output_ = true;
		return true;
	}

	{
		std::lock_guard<std::mutex> lock(async_mutex_);
		if (!shared_output_ready_) {
			return false;
		}
	}
	if (out_mutex_obs_->AcquireSync(1, 0) != S_OK) {
		return false;
	}
	obs_ctx_->CopyResource(obs_output_tex_, out_shared_obs_tex_);
	out_mutex_obs_->ReleaseSync(0);
	obs_ctx_->Flush();
	{
		std::lock_guard<std::mutex> lock(async_mutex_);
		shared_output_ready_ = false;
	}
	has_ever_produced_output_ = true;
	return true;
}

bool Bridge::ProcessTickAsync(ID3D11Texture2D *src_tex, float dt_seconds, double canvas_fps,
                              ID3D11Texture2D **out_tex) {
	PullAsyncOutputToObs();

	bool is_new = false;
	float phase_t = 1.0f;

	if (!cfg_.fg_enabled) {
		is_new = true;
		phase_t = 1.0f;
	} else {
		const double safe_canvas_fps = (canvas_fps > 1.0) ? canvas_fps : 30.0;
		const double safe_dt =
		    (dt_seconds > 0.0001f && dt_seconds < 0.25f) ? static_cast<double>(dt_seconds)
		                                                 : (1.0 / safe_canvas_fps);
		const double effective_target_fps = (cfg_.target_fps > 0.0) ? cfg_.target_fps : safe_canvas_fps;

		is_new = DetectNewSourceFrame(src_tex);
		if (is_new) {
			const bool was_long_pause = (elapsed_since_new_frame_ > 0.10);
			if (submitted_source_frames_ > 0 && elapsed_since_new_frame_ >= 0.005 && !was_long_pause) {
				smoothed_src_interval_ = 0.85 * smoothed_src_interval_ + 0.15 * elapsed_since_new_frame_;
			}
			if (was_long_pause) {
				snap_to_latest_ = true;
			}
			elapsed_since_new_frame_ = 0.0;
			duplicate_streak_ = 0;
			fixed_step_index_ = 0;
			++submitted_source_frames_;
			new_source_since_last_render_ = true;
		} else {
			elapsed_since_new_frame_ += safe_dt;
			++duplicate_streak_;
		}

		if (cfg_.cadence_mode == CadenceMode::AdaptiveTimestamp &&
		    effective_target_fps < safe_canvas_fps * 0.98 &&
		    submitted_source_frames_ > 1 &&
		    has_ever_produced_output_ &&
		    !snap_to_latest_) {
			target_frame_accum_ += safe_dt * effective_target_fps;
			if (target_frame_accum_ < 1.0) {
				*out_tex = obs_output_tex_;
				return true;
			}
			target_frame_accum_ = std::fmod(target_frame_accum_, 1.0);
		}

		const bool step_has_new = new_source_since_last_render_;
		new_source_since_last_render_ = false;

		if (submitted_source_frames_ < 2 || snap_to_latest_) {
			cadence_phase_ = 0.0;
			phase_t = 1.0f;
			snap_to_latest_ = false;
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
						cadence_phase_ = 0.0;
					}
					phase_t = static_cast<float>(cadence_phase_);
				} else if (duplicate_streak_ <= 1) {
					const double next_phase = cadence_phase_ + ratio;
					if (next_phase < 1.0) {
						cadence_phase_ = next_phase;
						phase_t = static_cast<float>(cadence_phase_);
					} else {
						cadence_phase_ = 0.99;
						phase_t = 1.0f;
					}
				} else {
					cadence_phase_ = 0.0;
					phase_t = 1.0f;
				}
			}
		} else {
			const double interval = std::clamp(smoothed_src_interval_, 0.005, 0.10);
			phase_t = static_cast<float>(std::clamp(elapsed_since_new_frame_ / interval, 0.0, 1.0));
		}
	}

	bool staged_new_input = false;
	if (is_new) {
		if (transfer_mode_ == TransferMode::CrossGpuStaging) {
			obs_ctx_->CopyResource(in_staging_obs_tex_, src_tex);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(obs_ctx_->Map(in_staging_obs_tex_, 0, D3D11_MAP_READ, 0, &mapped))) {
				auto &host_buf = async_in_buf_[in_host_slot_];
				for (uint32_t y = 0; y < input_height_; ++y) {
					const auto *src_row =
					    reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
					uint8_t *dst_row = host_buf.data() + static_cast<size_t>(y) * async_in_row_bytes_;
					std::memcpy(dst_row, src_row, async_in_row_bytes_);
				}
				obs_ctx_->Unmap(in_staging_obs_tex_, 0);
				staged_new_input = true;
			}
		} else if (transfer_mode_ == TransferMode::CrossGpuShared) {
			if (in_mutex_obs_->AcquireSync(0, 0) == S_OK) {
				obs_ctx_->CopyResource(in_shared_obs_tex_, src_tex);
				in_mutex_obs_->ReleaseSync(1);
				obs_ctx_->Flush();
				staged_new_input = true;
			}
		}
	}

	{
		std::lock_guard<std::mutex> lock(async_mutex_);
		if (staged_new_input) {
			if (transfer_mode_ == TransferMode::CrossGpuStaging) {
				std::swap(in_host_slot_, in_pending_slot_);
			} else {
				shared_input_ready_ = true;
			}
			pending_has_new_input_ = true;
		}
		pending_fg_enabled_ = cfg_.fg_enabled;
		pending_phase_t_ = phase_t;
		pending_tolerance_ = cfg_.timestamp_tolerance;
		has_pending_job_ = true;
	}
	last_phase_t_ = phase_t;
	worker_cv_.notify_one();

	if (!has_ever_produced_output_) {
		if (input_width_ == output_width_ && input_height_ == output_height_) {
			obs_ctx_->CopyResource(obs_output_tex_, src_tex);
			has_ever_produced_output_ = true;
		} else {
			{
				std::unique_lock<std::mutex> lock(async_mutex_);
				host_cv_.wait_for(lock, std::chrono::milliseconds(250), [this]() {
					return has_ready_output_ || shared_output_ready_ || worker_stop_;
				});
			}
			PullAsyncOutputToObs();
		}
	}

	*out_tex = obs_output_tex_;
	return true;
}

bool Bridge::ProcessTick(ID3D11Texture2D *src_tex, float dt_seconds, double canvas_fps,
                         ID3D11Texture2D **out_tex) {
	if (!ready_ || !src_tex || !out_tex) return false;

	if (!cfg_.fg_enabled && cfg_.scaling_type == ScalingType::Off) {
		*out_tex = src_tex;
		return true;
	}

	if (worker_running_) {
		return ProcessTickAsync(src_tex, dt_seconds, canvas_fps, out_tex);
	}

	if (!cfg_.fg_enabled) {
		if (!UploadSourceToCompute(src_tex)) {
			return false;
		}
		ID3D11Texture2D *compute_out = nullptr;
		{
			D3D11StateGuard guard(compute_ctx_);
			if (!RunScalingEffect(input_copy_srv_, &compute_out)) {
				return false;
			}
		}
		if (owns_compute_device_) {
			if (!DownloadComputeToObs(compute_out)) {
				return false;
			}
			*out_tex = obs_output_tex_;
			return true;
		}
		*out_tex = compute_out;
		return true;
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
		if (!PushFrame(src_tex)) {
			return false;
		}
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
			*out_tex = owns_compute_device_ ? obs_output_tex_ : output_tex_;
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
