#include "ui/station_logos.hpp"
#include "core/utf_utils.hpp"
#include "game/wheel_inject.hpp"

#include <vise.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace mikavistation::ui::logos {

namespace {

// Partial ABI mirror of vise_gameui_api_v1 (VISE 0.4+); skips 33 unused slots up to picture_load (+0x120).
struct GameUiPictureApi {
    uint32_t size;
    uint32_t version;
    uint32_t available;
    uint32_t reserved;
    void* ctx;
    void* unused[33];
    vise_status_t(VISE_CALL* picture_load)(void* ctx, const char* path, const char* name, uint64_t* out_key);
    vise_status_t(VISE_CALL* picture_release)(void* ctx, uint64_t key);
    vise_status_t(VISE_CALL* picture_bind)(void* ctx, uint64_t asset_key, uint64_t picture_key);
};

static_assert(offsetof(GameUiPictureApi, picture_load) == 0x18 + 33 * sizeof(void*));

using GetGameUiFn = int(VISE_CALL*)(void* out_api, uint32_t api_size);

struct LogoSlot {
    int index = -1;
    uint64_t asset_key = 0;
    std::filesystem::path jpg_path;
    std::string pic_name;
    uint64_t pic_key = 0;
    bool loaded = false;
    bool bound = false;
    bool failed = false;
};

std::filesystem::path g_temp_dir;
LogoSlot g_default_slot;
std::vector<LogoSlot> g_station_slots;
double g_tick_accum = 0.0;
bool g_prepared = false;

std::filesystem::path resolve_vise_scripts_dir() {
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    if (!core) return {};
    wchar_t mod_buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(core, mod_buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};

    std::filesystem::path core_dir = std::filesystem::path(mod_buf).parent_path();
    std::filesystem::path ini_path = core_dir / "vise.ini";
    std::wstring scripts_rel = L"scripts";

    std::ifstream f(ini_path);
    if (f) {
        std::string line;
        while (std::getline(f, line)) {
            std::string trimmed = core::trim_ascii(line);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') continue;
            size_t eq = trimmed.find('=');
            if (eq == std::string::npos) continue;
            std::string key = core::ascii_lower(core::trim_ascii(std::string_view(trimmed).substr(0, eq)));
            if (key == "scripts_dir") {
                std::string val = core::trim_ascii(std::string_view(trimmed).substr(eq + 1));
                if (!val.empty()) {
                    if (val.size() >= 2 && (val.front() == '"' || val.front() == '\'') && val.back() == val.front()) {
                        val = val.substr(1, val.size() - 2);
                    }
                    scripts_rel = core::utf8_to_wide(val);
                }
                break;
            }
        }
    }

    if (scripts_rel.size() >= 2 && scripts_rel[1] == L':') {
        return std::filesystem::path(scripts_rel);
    }
    return core_dir / scripts_rel;
}

bool encode_square_jpeg_from_decoder(IWICImagingFactory* factory, IWICBitmapDecoder* decoder, const std::filesystem::path& out_jpg) {
    IWICBitmapFrameDecode* frame = nullptr;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
        frame->Release();
        return false;
    }

    UINT side = w < h ? w : h;
    WICRect crop{static_cast<INT>((w - side) >> 1), static_cast<INT>((h - side) >> 1), static_cast<INT>(side), static_cast<INT>(side)};

    IWICBitmapClipper* clipper = nullptr;
    if (FAILED(factory->CreateBitmapClipper(&clipper)) || !clipper || FAILED(clipper->Initialize(frame, &crop))) {
        if (clipper) clipper->Release();
        frame->Release();
        return false;
    }

    UINT target = side > 256 ? 256 : side;
    IWICBitmapScaler* scaler = nullptr;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) || !scaler ||
        FAILED(scaler->Initialize(clipper, target, target, WICBitmapInterpolationModeFant))) {
        if (scaler) scaler->Release();
        clipper->Release();
        frame->Release();
        return false;
    }

    IWICFormatConverter* conv = nullptr;
    if (FAILED(factory->CreateFormatConverter(&conv)) || !conv ||
        FAILED(conv->Initialize(scaler, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        if (conv) conv->Release();
        scaler->Release();
        clipper->Release();
        frame->Release();
        return false;
    }

    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* enc_frame = nullptr;
    IPropertyBag2* props = nullptr;
    bool ok = false;

    if (SUCCEEDED(factory->CreateStream(&stream)) && stream &&
        SUCCEEDED(stream->InitializeFromFilename(out_jpg.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) && encoder &&
        SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&enc_frame, &props)) && enc_frame) {
        if (props) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT var{};
            VariantInit(&var);
            var.vt = VT_R4;
            var.fltVal = 0.92f;
            props->Write(1, &opt, &var);
        }
        if (SUCCEEDED(enc_frame->Initialize(props)) &&
            SUCCEEDED(enc_frame->SetSize(target, target))) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
            enc_frame->SetPixelFormat(&pf);
            if (SUCCEEDED(enc_frame->WriteSource(conv, nullptr)) &&
                SUCCEEDED(enc_frame->Commit()) &&
                SUCCEEDED(encoder->Commit())) {
                ok = true;
            }
        }
    }

    if (props) props->Release();
    if (enc_frame) enc_frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    conv->Release();
    scaler->Release();
    clipper->Release();
    frame->Release();
    return ok;
}

bool convert_file_to_square_jpeg(const std::filesystem::path& src, const std::filesystem::path& dst) {
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_co = SUCCEEDED(co_hr);

    IWICImagingFactory* factory = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) && factory) {
        IWICBitmapDecoder* decoder = nullptr;
        if (SUCCEEDED(factory->CreateDecoderFromFilename(src.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) && decoder) {
            ok = encode_square_jpeg_from_decoder(factory, decoder, dst);
            decoder->Release();
        }
        factory->Release();
    }
    if (did_co) CoUninitialize();
    return ok;
}

bool extract_default_logo_jpeg(const std::filesystem::path& out_jpg) {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&extract_default_logo_jpeg),
        &self);
    if (!self) return false;

    // MAKEINTRESOURCEW(10) == RT_RCDATA; embedded from src/default_logo.rc.
    HRSRC res = FindResourceW(self, L"MIKA_DEFAULT_LOGO", MAKEINTRESOURCEW(10));
    if (!res) return false;
    HGLOBAL mem = LoadResource(self, res);
    DWORD sz = SizeofResource(self, res);
    const void* data = mem ? LockResource(mem) : nullptr;
    if (!data || sz == 0) return false;

    std::filesystem::path tmp_png = out_jpg;
    tmp_png += L".png";
    {
        std::ofstream f(tmp_png, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(static_cast<const char*>(data), static_cast<std::streamsize>(sz));
    }
    bool ok = convert_file_to_square_jpeg(tmp_png, out_jpg);
    std::error_code ec;
    std::filesystem::remove(tmp_png, ec);
    return ok;
}

bool query_gameui_api(GameUiPictureApi& out) {
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    if (!core) return false;
    auto fn = reinterpret_cast<GetGameUiFn>(GetProcAddress(core, "vise_core_get_gameui_api"));
    if (!fn) return false;
    out = GameUiPictureApi{};
    if (fn(&out, sizeof(out)) == 0) return false;
    if (out.version != 1 || out.size < offsetof(GameUiPictureApi, picture_bind) + sizeof(out.picture_bind)) {
        return false;
    }
    return out.ctx && out.picture_load && out.picture_release && out.picture_bind;
}

}

bool prepare(const std::vector<core::StationConfig>& stations, game::LogFn log) {
    g_station_slots.clear();
    g_default_slot = LogoSlot{};
    g_prepared = false;

    std::filesystem::path scripts_dir = resolve_vise_scripts_dir();
    if (scripts_dir.empty()) {
        if (log) log("logos: vise_core.dll not available yet");
        return false;
    }

    // VISE only loads pictures from its configured scripts_dir; stage temporary JPEGs there.
    g_temp_dir = scripts_dir / "mika-custom-stations-logos";
    std::error_code ec;
    std::filesystem::create_directories(g_temp_dir, ec);

    g_default_slot.pic_name = "mika_default_logo";
    g_default_slot.jpg_path = g_temp_dir / "default.jpg";
    if (!extract_default_logo_jpeg(g_default_slot.jpg_path)) {
        g_default_slot.failed = true;
    }

    g_station_slots.reserve(stations.size());
    for (size_t i = 0; i < stations.size(); ++i) {
        LogoSlot slot;
        slot.index = static_cast<int>(i);
        slot.asset_key = stations[i].logo_key;
        slot.pic_name = "mika_station_" + std::to_string(i);
        if (!stations[i].logo_path.empty()) {
            slot.jpg_path = g_temp_dir / ("station-" + std::to_string(i) + ".jpg");
            if (!convert_file_to_square_jpeg(stations[i].logo_path, slot.jpg_path)) {
                slot.jpg_path.clear();
            }
        }
        g_station_slots.push_back(std::move(slot));
    }

    g_prepared = true;
    if (log) log("logos: prepared %zu slots in %s", g_station_slots.size(), core::wide_to_utf8(g_temp_dir.wstring()).c_str());
    return true;
}

void tick(double dt_seconds, game::LogFn log) {
    if (!g_prepared) return;
    g_tick_accum += dt_seconds;
    if (g_tick_accum < 0.25) return;
    g_tick_accum = 0.0;

    GameUiPictureApi ui{};
    if (!query_gameui_api(ui)) return;

    if (!g_default_slot.loaded && !g_default_slot.failed && !g_default_slot.jpg_path.empty()) {
        std::string p = core::wide_to_utf8(g_default_slot.jpg_path.wstring());
        vise_status_t st = ui.picture_load(ui.ctx, p.c_str(), g_default_slot.pic_name.c_str(), &g_default_slot.pic_key);
        if (st == VISE_OK) {
            g_default_slot.loaded = true;
        } else if (st != VISE_ERR_UNAVAILABLE) {
            g_default_slot.failed = true;
            if (log) log("logos: default picture_load failed (%d)", static_cast<int>(st));
        }
    }

    for (auto& slot : g_station_slots) {
        if (slot.bound) continue;
        if (!slot.jpg_path.empty() && !slot.loaded && !slot.failed) {
            std::string p = core::wide_to_utf8(slot.jpg_path.wstring());
            vise_status_t st = ui.picture_load(ui.ctx, p.c_str(), slot.pic_name.c_str(), &slot.pic_key);
            if (st == VISE_OK) {
                slot.loaded = true;
            } else if (st == VISE_ERR_UNAVAILABLE) {
                continue;
            } else {
                slot.failed = true;
            }
        }

        // Bind VISE's picture_key to the MurmurHash3 asset_key stored in audRadioAudioEntity's UI table (+0x08).
        uint64_t use_key = slot.loaded ? slot.pic_key : (g_default_slot.loaded ? g_default_slot.pic_key : 0);
        if (use_key != 0) {
            vise_status_t bst = ui.picture_bind(ui.ctx, slot.asset_key, use_key);
            if (bst == VISE_OK) {
                slot.bound = true;
                game::wheel::update_logo(slot.index, slot.asset_key, log);
            }
        }
    }
}

void shutdown() {
    if (!g_prepared) return;
    GameUiPictureApi ui{};
    if (query_gameui_api(ui)) {
        for (auto& slot : g_station_slots) {
            if (slot.bound) {
                ui.picture_bind(ui.ctx, slot.asset_key, 0);
                slot.bound = false;
            }
            if (slot.loaded && slot.pic_key != 0) {
                ui.picture_release(ui.ctx, slot.pic_key);
                slot.loaded = false;
            }
        }
        if (g_default_slot.loaded && g_default_slot.pic_key != 0) {
            ui.picture_release(ui.ctx, g_default_slot.pic_key);
            g_default_slot.loaded = false;
        }
    }

    std::error_code ec;
    if (!g_temp_dir.empty()) {
        std::filesystem::remove_all(g_temp_dir, ec);
    }
    g_station_slots.clear();
    g_prepared = false;
}

}
