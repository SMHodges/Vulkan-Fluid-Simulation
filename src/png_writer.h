#pragma once
// minimal PNG writer - uses WIC for compressed output with a raw store-block fallback

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

inline bool savePngWIC(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool shouldUninit = SUCCEEDED(hrInit);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;

    std::wstring wpath(path.begin(), path.end());
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) {
        // convert RGBA to BGRA for consistent WIC PNG encoder support
        const size_t n = size_t(w) * h;
        std::vector<uint8_t> bgra(n * 4);
        for (size_t i = 0; i < n; ++i) {
            bgra[i * 4 + 0] = rgba[i * 4 + 2];
            bgra[i * 4 + 1] = rgba[i * 4 + 1];
            bgra[i * 4 + 2] = rgba[i * 4 + 0];
            bgra[i * 4 + 3] = 255;
        }
        hr = frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()), bgra.data());
    }
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    bool ok = SUCCEEDED(hr);

    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (shouldUninit) CoUninitialize();
    return ok;
}

inline uint32_t pngCrc32(const uint8_t* data, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
        }
    }
    return ~c;
}

inline void pngPutBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t((v >> 24) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t(v & 0xFF));
}

inline void pngWriteChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    pngPutBE32(out, static_cast<uint32_t>(len));
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    if (len) out.insert(out.end(), data, data + len);
    pngPutBE32(out, pngCrc32(out.data() + start, 4 + len));
}

inline bool savePngFallback(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    const size_t rowBytes = size_t(w) * 3 + 1;
    std::vector<uint8_t> raw(rowBytes * h);
    uint32_t s1 = 1, s2 = 0;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* dst = raw.data() + y * rowBytes;
        dst[0] = 0; // no scanline filter
        const uint8_t* src = rgba + size_t(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            dst[1 + x * 3 + 0] = src[x * 4 + 0];
            dst[1 + x * 3 + 1] = src[x * 4 + 1];
            dst[1 + x * 3 + 2] = src[x * 4 + 2];
        }
        for (size_t i = 0; i < rowBytes; ++i) {
            s1 += dst[i]; if (s1 >= 65521u) s1 -= 65521u;
            s2 += s1;     if (s2 >= 65521u) s2 -= 65521u;
        }
    }

    std::vector<uint8_t> z;
    z.reserve(raw.size() + (raw.size() / 65535 + 1) * 5 + 8);
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t chunk = (raw.size() - pos > 65535) ? 65535 : (raw.size() - pos);
        bool last = (pos + chunk == raw.size());
        z.push_back(last ? 0x01 : 0x00);
        uint16_t len16 = static_cast<uint16_t>(chunk);
        uint16_t nlen16 = static_cast<uint16_t>(~len16);
        z.push_back(uint8_t(len16 & 0xFF));  z.push_back(uint8_t(len16 >> 8));
        z.push_back(uint8_t(nlen16 & 0xFF)); z.push_back(uint8_t(nlen16 >> 8));
        z.insert(z.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    pngPutBE32(z, (s2 << 16) | s1);

    std::vector<uint8_t> png;
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.insert(png.end(), sig, sig + 8);
    uint8_t ihdr[13] = {
        uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
        uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h),
        8, 2, 0, 0, 0
    };
    pngWriteChunk(png, "IHDR", ihdr, 13);
    pngWriteChunk(png, "IDAT", z.data(), z.size());
    pngWriteChunk(png, "IEND", nullptr, 0);

    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
    bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

inline bool savePng(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    return savePngWIC(path, rgba, w, h) || savePngFallback(path, rgba, w, h);
}
