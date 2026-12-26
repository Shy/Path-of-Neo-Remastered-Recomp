// LOCAL (PON): launcher art from the player's own game (app/main.cpp ArtTick): a frame read back by the backend is
// written as launcher_art\<stem>.jpg beside the exe, and the display preview dp_<shape>.jpg at a third of its size when
// the stem is a background bg_<shape>. Written on its own thread; the files never ship.
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"

namespace gpu {

using Microsoft::WRL::ComPtr;

namespace {
// LOCAL (PON): a 960x540 luma copy of every preview frame saved this run, so Make previews can tell whether a before and
// after picture really differ (PvDiff), whatever the jpeg does to them
std::mutex g_sig_mu;
std::map<std::string, std::vector<uint8_t>> g_sig;
bool Save(IWICImagingFactory* wic, IWICBitmapSource* src, const std::filesystem::path& file) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    const std::filesystem::path tmp = file.wstring() + L".part";
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    bool ok = SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, &props));
    if (ok) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = 0.9f;
        props->Write(1, &opt, &v);
        ok = SUCCEEDED(frame->Initialize(props.Get())) && SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
             SUCCEEDED(frame->WriteSource(conv.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
    }
    props.Reset();
    frame.Reset();
    enc.Reset();
    stream.Reset();
    std::error_code ec;
    if (ok) std::filesystem::rename(tmp, file, ec);
    else std::filesystem::remove(tmp, ec);
    return ok && !ec;
}
}  // namespace

// LOCAL (PON): how different two preview frames are: the share of the picture (percent) whose brightness moved by more than
// 10 of 255, and the mean change; false when either is missing
bool PvDiff(const std::string& a, const std::string& b, double& share, double& mean, double& fx, double& fy) {
    std::lock_guard<std::mutex> l(g_sig_mu);
    auto x = g_sig.find(a), y = g_sig.find(b);
    if (x == g_sig.end() || y == g_sig.end() || x->second.size() != y->second.size() || x->second.empty()) return false;
    size_t n = 0;
    double sum = 0;
    double tile[8][6] = {};  // where it changed most: 8 x 6 tiles of the 960 x 540 signature
    for (size_t i = 0; i < x->second.size(); i++) {
        const int d = std::abs(int(x->second[i]) - int(y->second[i]));
        sum += d;
        n += d > 10;
        tile[(i % 960) / 120][(i / 960) / 90] += d;
    }
    double best = -1;
    fx = fy = 0.5;
    for (int tx = 0; tx < 8; tx++)
        for (int ty = 0; ty < 6; ty++)
            if (tile[tx][ty] > best) best = tile[tx][ty], fx = (tx + 0.5) / 8, fy = (ty + 0.5) / 6;
    share = 100.0 * double(n) / double(x->second.size());
    mean = sum / double(x->second.size());
    return true;
}

// px: w x h BGRA rows (as the backend's read back gives them)
void WriteArtJpeg(std::string stem, std::vector<uint8_t> px, uint32_t w, uint32_t h, uint32_t out_w) {
    std::thread([stem = std::move(stem), px = std::move(px), w, h, out_w] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IWICBitmap> bmp;
            for (size_t i = 3; i < px.size(); i += 4) const_cast<uint8_t&>(px[i]) = 255;
            const std::filesystem::path dir = app::ExeDir() / "launcher_art";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (stem.rfind("pv_", 0) == 0 && stem.find("_c") != std::string::npos) {  // LOCAL (PON): a candidate cutscene frame: how good a picture it is (not blown out, not dark, detailed); main.cpp keeps the best
                const uint32_t x0 = w / 20, x1 = w - x0, y0 = h * 15 / 100, y1 = h * 85 / 100;  // inside the bars
                double sum = 0, grad = 0, hot = 0, dark = 0, n = 0;
                auto L = [&](uint32_t x, uint32_t y) { const uint8_t* p = &px[(size_t(y) * w + x) * 4]; return 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2]; };
                for (uint32_t y = y0; y + 4 < y1; y += 4)
                    for (uint32_t x = x0; x + 4 < x1; x += 4) {
                        const double l = L(x, y);
                        sum += l, n++, hot += l > 235, dark += l < 20;
                        grad += std::abs(l - L(x + 4, y)) + std::abs(l - L(x, y + 4));
                    }
                const double mean = n ? sum / n : 0, detail = n ? grad / n : 0, hotf = n ? hot / n : 1, darkf = n ? dark / n : 1;
                double score = detail * std::max(0.0, 1.0 - hotf * 3.0) * std::max(0.0, 1.0 - darkf * 1.5);
                if (mean < 35 || mean > 190) score *= 0.2;
                if (FILE* f = _wfopen((dir / "pv_scores.txt").c_str(), L"a")) std::fprintf(f, "%s %.4f\n", stem.c_str(), score), std::fclose(f);
            }
            if (stem.rfind("pv_", 0) == 0) {  // LOCAL (PON): its brightness signature
                const uint32_t gw = 960, gh = 540;
                std::vector<uint8_t> sig(size_t(gw) * gh);
                for (uint32_t gy = 0; gy < gh; gy++)
                    for (uint32_t gx = 0; gx < gw; gx++) {
                        const uint32_t x0 = uint64_t(gx) * w / gw, x1 = std::max(x0 + 1, uint32_t(uint64_t(gx + 1) * w / gw));
                        const uint32_t y0 = uint64_t(gy) * h / gh, y1 = std::max(y0 + 1, uint32_t(uint64_t(gy + 1) * h / gh));
                        double sum = 0;
                        uint32_t cnt = 0;
                        for (uint32_t y = y0; y < y1 && y < h; y++)
                            for (uint32_t x = x0; x < x1 && x < w; x++) {
                                const uint8_t* p = &px[(size_t(y) * w + x) * 4];
                                sum += 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2], cnt++;
                            }
                        sig[size_t(gy) * gw + gx] = uint8_t(cnt ? sum / cnt : 0);
                    }
                std::lock_guard<std::mutex> l(g_sig_mu);
                g_sig[stem] = std::move(sig);
            }
            if (stem.rfind("pv_rn_", 0) == 0) {  // LOCAL (PON): a crop of the middle at the pixels the game drew, no scaling: how fine the picture is
                const uint32_t cw = w / 4, ch = h / 4, cx = w * 3 / 8, cy = h * 3 / 8;
                std::vector<uint8_t> crop(size_t(cw) * ch * 4);
                for (uint32_t y = 0; y < ch; y++) std::memcpy(&crop[size_t(y) * cw * 4], &px[(size_t(y + cy) * w + cx) * 4], size_t(cw) * 4);
                ComPtr<IWICImagingFactory> wic2;
                ComPtr<IWICBitmap> bmp2;
                if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic2))) &&
                    SUCCEEDED(wic2->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppBGRA, cw * 4, UINT(crop.size()), crop.data(), &bmp2)))
                    LOGR("launcher art: %s.jpg %ux%u native crop %s", stem.c_str(), cw, ch, Save(wic2.Get(), bmp2.Get(), dir / (stem + ".jpg")) ? "written" : "NOT written");
                CoUninitialize();
                return;
            }
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                SUCCEEDED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, w * 4, UINT(px.size()),
                                                      const_cast<BYTE*>(px.data()), &bmp))) {
                uint32_t ow = out_w ? out_w : w, oh = h;
                if (stem.rfind("pv_", 0) == 0) ow = std::max(1u, uint32_t(uint64_t(ow) * 1080 / h)), oh = 1080;  // LOCAL (PON): previews at one size, whatever the render scale
                ComPtr<IWICBitmapScaler> full, shrunk;
                bool ok = SUCCEEDED(wic->CreateBitmapScaler(&full)) &&
                          SUCCEEDED(full->Initialize(bmp.Get(), ow, oh, WICBitmapInterpolationModeHighQualityCubic)) &&
                          Save(wic.Get(), full.Get(), dir / (stem + ".jpg"));
                LOGR("launcher art: %s.jpg %ux%u (from %ux%u) %s", stem.c_str(), ow, oh, w, h, ok ? "written" : "NOT written");
                if (ok && stem.rfind("bg_", 0) == 0 && stem != "bg_paused" && SUCCEEDED(wic->CreateBitmapScaler(&shrunk)) &&
                    SUCCEEDED(shrunk->Initialize(bmp.Get(), std::max(1u, ow / 3), std::max(1u, h / 3), WICBitmapInterpolationModeFant)))
                    Save(wic.Get(), shrunk.Get(), dir / ("dp_" + stem.substr(3) + ".jpg"));
            }
        }
        CoUninitialize();
    }).detach();
}

}  // namespace gpu
