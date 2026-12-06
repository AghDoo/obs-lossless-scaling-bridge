#include "lsfg-bridge.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <d3d11.h>
#include <dxgi.h>
#include <string>
#include <vector>

namespace {

std::wstring ResolveDllPath() {
	if (const wchar_t *env_path = _wgetenv(L"LOSSLESS_DLL_PATH"); env_path && *env_path) {
		const DWORD attrs = GetFileAttributesW(env_path);
		if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
			return env_path;
		}
	}
	const wchar_t drives[] = {L'C', L'D', L'E', L'F'};
	const wchar_t *suffixes[] = {
	    L":\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll",
	    L":\\SteamLibrary\\steamapps\\common\\Lossless Scaling\\Lossless.dll",
	};
	for (wchar_t d : drives) {
		for (const wchar_t *suf : suffixes) {
			std::wstring candidate(1, d);
			candidate += suf;
			const DWORD attrs = GetFileAttributesW(candidate.c_str());
			if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
				return candidate;
			}
		}
	}
	return L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Lossless Scaling\\Lossless.dll";
}

struct TextureStats {
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t non_zero_rgb_pixels = 0;
	uint8_t min_alpha = 255;
	uint8_t max_alpha = 0;
	double bar_centroid_x = -1.0;
	uint32_t bright_cols = 0;
	uint64_t luma_sum = 0;
};

void FillTestPattern(std::vector<uint8_t> &rgba, uint32_t w, uint32_t h, int bar_x, int bar_w) {
	rgba.resize(static_cast<size_t>(w) * h * 4);
	for (uint32_t y = 0; y < h; ++y) {
		uint8_t *row = rgba.data() + static_cast<size_t>(y) * w * 4;
		for (uint32_t x = 0; x < w; ++x) {
			// Subtle textured background so optical flow has stable global reference features
			const uint8_t bg_r = static_cast<uint8_t>(24 + ((x / 32 + y / 32) % 2) * 16);
			const uint8_t bg_g = static_cast<uint8_t>(28 + (y * 24) / h);
			const uint8_t bg_b = static_cast<uint8_t>(36 + (x * 24) / w);

			const bool in_bar = (static_cast<int>(x) >= bar_x && static_cast<int>(x) < bar_x + bar_w &&
			                     y >= h / 6 && y < (h * 5) / 6);
			const size_t idx = static_cast<size_t>(x) * 4;
			if (in_bar) {
				row[idx + 0] = 245;
				row[idx + 1] = 235;
				row[idx + 2] = 60;
				row[idx + 3] = 255;
			} else {
				row[idx + 0] = bg_r;
				row[idx + 1] = bg_g;
				row[idx + 2] = bg_b;
				row[idx + 3] = 255;
			}
		}
	}
}

bool UploadRgbaTexture(ID3D11Device *dev, uint32_t w, uint32_t h, const std::vector<uint8_t> &rgba,
                       ID3D11Texture2D **out_tex) {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem = rgba.data();
	init.SysMemPitch = w * 4;
	return SUCCEEDED(dev->CreateTexture2D(&desc, &init, out_tex));
}

bool InspectTexture(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, TextureStats &stats) {
	if (!tex) return false;
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	stats.width = desc.Width;
	stats.height = desc.Height;

	D3D11_TEXTURE2D_DESC st_desc = desc;
	st_desc.Usage = D3D11_USAGE_STAGING;
	st_desc.BindFlags = 0;
	st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	st_desc.MiscFlags = 0;

	ID3D11Texture2D *staging = nullptr;
	if (FAILED(dev->CreateTexture2D(&st_desc, nullptr, &staging)) || !staging) {
		return false;
	}
	ctx->CopyResource(staging, tex);
	ctx->Flush();

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
		staging->Release();
		return false;
	}

	const uint32_t sample_step_y = 8;
	const uint32_t sample_step_x = 8;
	for (uint32_t y = 0; y < desc.Height; y += sample_step_y) {
		const uint8_t *row = reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
		for (uint32_t x = 0; x < desc.Width; x += sample_step_x) {
			const uint8_t r = row[x * 4 + 0];
			const uint8_t g = row[x * 4 + 1];
			const uint8_t b = row[x * 4 + 2];
			const uint8_t a = row[x * 4 + 3];
			if (r > 0 || g > 0 || b > 0) ++stats.non_zero_rgb_pixels;
			if (a < stats.min_alpha) stats.min_alpha = a;
			if (a > stats.max_alpha) stats.max_alpha = a;
			stats.luma_sum += static_cast<uint64_t>(r) + g + b;
		}
	}

	const uint32_t mid_y = desc.Height / 2;
	const uint8_t *mid_row =
	    reinterpret_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(mid_y) * mapped.RowPitch;
	double weighted_x = 0.0;
	double weight_sum = 0.0;
	for (uint32_t x = 0; x < desc.Width; ++x) {
		const uint8_t r = mid_row[x * 4 + 0];
		const uint8_t g = mid_row[x * 4 + 1];
		const uint8_t b = mid_row[x * 4 + 2];
		const int yellow_score = static_cast<int>(r) + static_cast<int>(g) - static_cast<int>(b);
		if (yellow_score > 250) {
			++stats.bright_cols;
			const double w = static_cast<double>(yellow_score - 250);
			weighted_x += static_cast<double>(x) * w;
			weight_sum += w;
		}
	}
	if (weight_sum > 0.0) {
		stats.bar_centroid_x = weighted_x / weight_sum;
	}

	ctx->Unmap(staging, 0);
	staging->Release();
	return true;
}

bool RunLsfgOnlyTest(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::wstring &dll_path) {
	std::printf("\n=== Test 1: LSFG 3.1 Headless 23.976 -> 30 FPS (1920x1080) ===\n");
	lsfg::Bridge bridge;
	lsfg::Config cfg;
	cfg.dll_path = dll_path;
	cfg.fg_enabled = true;
	cfg.cadence_mode = lsfg::CadenceMode::FixedCadence;
	cfg.source_fps = 24000.0 / 1001.0;
	cfg.fg_flow_scale = 100;
	cfg.scaling_type = lsfg::ScalingType::Off;

	if (!bridge.Configure(dev, ctx, 1920, 1080, cfg)) {
		std::printf("FAIL: Bridge::Configure failed: %s\n", bridge.LastError().c_str());
		return false;
	}

	std::vector<uint8_t> buf;
	const int bar_positions[5] = {300, 420, 540, 660, 780};
	std::vector<ID3D11Texture2D *> frames(5, nullptr);
	for (int i = 0; i < 5; ++i) {
		FillTestPattern(buf, 1920, 1080, bar_positions[i], 80);
		if (!UploadRgbaTexture(dev, 1920, 1080, buf, &frames[i])) {
			std::printf("FAIL: UploadRgbaTexture failed for frame %d\n", i);
			return false;
		}
	}

	auto cleanup = [&]() {
		for (auto *&t : frames) {
			if (t) {
				t->Release();
				t = nullptr;
			}
		}
		bridge.Shutdown();
	};

	// Push first 3 frames explicitly to prime LSFG3 optical flow history, then test phase interpolation
	for (int i = 0; i < 3; ++i) {
		if (!bridge.PushFrame(frames[i])) {
			std::printf("FAIL: PushFrame(%d) failed: %s\n", i, bridge.LastError().c_str());
			cleanup();
			return false;
		}
	}

	ID3D11Texture2D *interp_tex = nullptr;
	if (!bridge.RenderAtPhase(0.5f, &interp_tex) || !interp_tex) {
		std::printf("FAIL: RenderAtPhase(0.5) failed: %s\n", bridge.LastError().c_str());
		cleanup();
		return false;
	}

	TextureStats interp_stats{};
	if (!InspectTexture(dev, ctx, interp_tex, interp_stats)) {
		std::printf("FAIL: InspectTexture failed\n");
		cleanup();
		return false;
	}
	std::printf("  Interpolated t=0.50 between bar@%d and bar@%d -> size=%ux%u, nonZero=%u, alpha=[%u..%u], centroid=%.2f (brightCols=%u)\n",
	            bar_positions[1] + 40, bar_positions[2] + 40,
	            interp_stats.width, interp_stats.height,
	            interp_stats.non_zero_rgb_pixels,
	            interp_stats.min_alpha, interp_stats.max_alpha,
	            interp_stats.bar_centroid_x, interp_stats.bright_cols);

	if (interp_stats.width != 1920 || interp_stats.height != 1080 || interp_stats.non_zero_rgb_pixels < 1000) {
		std::printf("FAIL: Interpolated texture appears empty or wrong dimensions\n");
		cleanup();
		return false;
	}

	// Reconfigure cleanly for 6-tick FixedCadence ProcessTick test (23.976 -> 30 FPS pattern: F0, F1, F2, F3, F3dup, F4)
	if (!bridge.Configure(dev, ctx, 1920, 1080, cfg)) {
		std::printf("FAIL: Bridge::Configure for ProcessTick failed: %s\n", bridge.LastError().c_str());
		cleanup();
		return false;
	}
	const int tick_src_idx[6] = {0, 1, 2, 3, 3, 4};
	const float dt = 1.0f / 30.0f;
	for (int tick = 0; tick < 6; ++tick) {
		ID3D11Texture2D *out_tex = nullptr;
		if (!bridge.ProcessTick(frames[tick_src_idx[tick]], dt, 30.0, &out_tex) || !out_tex) {
			std::printf("FAIL: ProcessTick(%d) failed: %s\n", tick, bridge.LastError().c_str());
			cleanup();
			return false;
		}
		TextureStats tick_stats{};
		InspectTexture(dev, ctx, out_tex, tick_stats);
		std::printf("  Tick %d (src=F%d, analyzed=%llu, phase_t=%.3f) -> centroid=%.2f, alpha=[%u..%u], nonZero=%u\n",
		            tick, tick_src_idx[tick],
		            static_cast<unsigned long long>(bridge.AnalyzedFrames()),
		            bridge.LastPhaseT(),
		            tick_stats.bar_centroid_x, tick_stats.min_alpha, tick_stats.max_alpha,
		            tick_stats.non_zero_rgb_pixels);
		if (tick_stats.non_zero_rgb_pixels < 1000) {
			std::printf("FAIL: Tick %d output is empty\n", tick);
			cleanup();
			return false;
		}
	}

	cleanup();
	std::printf("PASS: Test 1 succeeded.\n");
	return true;
}

bool RunScalingCase(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::wstring &dll_path,
                    const char *label, lsfg::ScalingType scaling_type, int subtype,
                    float scale_factor, bool with_fg) {
	std::printf("\n=== Scaling Test (%s, FG=%s, factor=%.2fx) ===\n",
	            label, with_fg ? "On" : "Off", scale_factor);

	lsfg::Bridge bridge;
	lsfg::Config cfg;
	cfg.dll_path = dll_path;
	cfg.fg_enabled = with_fg;
	cfg.cadence_mode = lsfg::CadenceMode::FixedCadence;
	cfg.source_fps = 24000.0 / 1001.0;
	cfg.scaling_type = scaling_type;
	cfg.scaling_subtype = subtype;
	cfg.scale_factor = scale_factor;
	cfg.sharpness = 3;

	if (!bridge.Configure(dev, ctx, 1920, 1080, cfg)) {
		std::printf("FAIL: Configure failed: %s\n", bridge.LastError().c_str());
		return false;
	}

	std::vector<uint8_t> buf;
	ID3D11Texture2D *f0 = nullptr;
	ID3D11Texture2D *f1 = nullptr;
	ID3D11Texture2D *f2 = nullptr;
	FillTestPattern(buf, 1920, 1080, 320, 80);
	UploadRgbaTexture(dev, 1920, 1080, buf, &f0);
	FillTestPattern(buf, 1920, 1080, 440, 80);
	UploadRgbaTexture(dev, 1920, 1080, buf, &f1);
	FillTestPattern(buf, 1920, 1080, 560, 80);
	UploadRgbaTexture(dev, 1920, 1080, buf, &f2);

	auto cleanup = [&]() {
		if (f0) f0->Release();
		if (f1) f1->Release();
		if (f2) f2->Release();
		bridge.Shutdown();
	};

	if (!f0 || !f1 || !f2) {
		std::printf("FAIL: Failed to upload test frames\n");
		cleanup();
		return false;
	}

	ID3D11Texture2D *out_tex = nullptr;
	bool ok = true;
	ok = ok && bridge.ProcessTick(f0, 1.0f / 30.0f, 30.0, &out_tex);
	if (with_fg) {
		ok = ok && bridge.ProcessTick(f1, 1.0f / 30.0f, 30.0, &out_tex);
		ok = ok && bridge.ProcessTick(f2, 1.0f / 30.0f, 30.0, &out_tex);
		ok = ok && bridge.ProcessTick(f2, 1.0f / 30.0f, 30.0, &out_tex);
	}
	if (!ok || !out_tex) {
		std::printf("FAIL: ProcessTick failed: %s\n", bridge.LastError().c_str());
		cleanup();
		return false;
	}

	TextureStats stats{};
	if (!InspectTexture(dev, ctx, out_tex, stats)) {
		std::printf("FAIL: InspectTexture failed\n");
		cleanup();
		return false;
	}

	const uint32_t exp_w = bridge.OutputWidth();
	const uint32_t exp_h = bridge.OutputHeight();
	std::printf("  Output size=%ux%u (expected %ux%u), nonZero=%u, alpha=[%u..%u], centroid=%.2f\n",
	            stats.width, stats.height, exp_w, exp_h,
	            stats.non_zero_rgb_pixels, stats.min_alpha, stats.max_alpha, stats.bar_centroid_x);

	if (stats.width != exp_w || stats.height != exp_h || stats.non_zero_rgb_pixels < 1000) {
		std::printf("FAIL: Invalid output dimensions or empty frame\n");
		cleanup();
		return false;
	}

	cleanup();
	std::printf("PASS: %s succeeded.\n", label);
	return true;
}

} // namespace

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	D3D_FEATURE_LEVEL fl{};

	HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
	                               D3D11_SDK_VERSION, &dev, &fl, &ctx);
	if (FAILED(hr) || !dev || !ctx) {
		std::printf("FAIL: D3D11CreateDevice failed (HRESULT=0x%08X)\n", static_cast<uint32_t>(hr));
		return 1;
	}

	IDXGIDevice *dxgi_dev = nullptr;
	if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_dev))) && dxgi_dev) {
		IDXGIAdapter *adapter = nullptr;
		if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(adapter->GetDesc(&desc))) {
				std::printf("GPU Adapter: %ls (VendorId=0x%04X, FeatureLevel=0x%X)\n",
				            desc.Description, desc.VendorId, static_cast<unsigned>(fl));
			}
			adapter->Release();
		}
		dxgi_dev->Release();
	}

	const std::wstring dll_path = ResolveDllPath();
	std::printf("Lossless.dll: %ls\n", dll_path.c_str());

	bool all_ok = true;
	all_ok = RunLsfgOnlyTest(dev, ctx, dll_path) && all_ok;
	all_ok = RunScalingCase(dev, ctx, dll_path, "LSFG 3.1 + LS1 1.5x", lsfg::ScalingType::LS1, 0, 1.5f, true) && all_ok;
	all_ok = RunScalingCase(dev, ctx, dll_path, "AMD FSR Optimized 1.5x", lsfg::ScalingType::FSR, 1, 1.5f, false) && all_ok;
	all_ok = RunScalingCase(dev, ctx, dll_path, "Anime4K Large 1.5x", lsfg::ScalingType::Anime4K, 2, 1.5f, false) && all_ok;

	ctx->Release();
	dev->Release();

	if (!all_ok) {
		std::printf("\nOVERALL RESULT: FAIL\n");
		return 1;
	}
	std::printf("\nOVERALL RESULT: ALL TESTS PASSED\n");
	return 0;
}
