#include "capture/WindowCapture.h"

#include <windows.h>

#include <d3d11.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>

#include "util/Log.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

using Microsoft::WRL::ComPtr;

namespace gl {
namespace {

std::string wideParaUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                          s.data(), n, nullptr, nullptr);
    return s;
}

std::string nomeDoExecutavel(DWORD pid) {
    if (pid == 0) return {};
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};

    wchar_t caminho[MAX_PATH]{};
    DWORD tam = MAX_PATH;
    std::string resultado;
    if (::QueryFullProcessImageNameW(proc, 0, caminho, &tam) && tam > 0) {
        std::wstring ws(caminho, tam);
        const size_t barra = ws.find_last_of(L"\\/");
        if (barra != std::wstring::npos) ws = ws.substr(barra + 1);
        if (ws.size() > 4) {
            std::wstring ext = ws.substr(ws.size() - 4);
            for (auto& ch : ext) ch = static_cast<wchar_t>(::towlower(ch));
            if (ext == L".exe") ws.resize(ws.size() - 4);
        }
        resultado = wideParaUtf8(ws);
    }
    ::CloseHandle(proc);
    return resultado;
}

struct EnumContext {
    HWND ignorar = nullptr;
    std::vector<WindowInfo> lista;
};

BOOL CALLBACK callbackEnumJanelas(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumContext*>(lparam);
    if (!ctx || hwnd == ctx->ignorar) return TRUE;
    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) return TRUE;

    const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;
    if (::GetWindow(hwnd, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return TRUE;

    // Filtra janelas UWP/Win11 suspensas ou em outra área de trabalho virtual.
    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        return TRUE;
    }

    const int len = ::GetWindowTextLengthW(hwnd);
    if (len <= 0) return TRUE;

    std::wstring tituloW(static_cast<size_t>(len), L'\0');
    const int lidos = ::GetWindowTextW(hwnd, tituloW.data(), len + 1);
    if (lidos <= 0) return TRUE;
    tituloW.resize(static_cast<size_t>(lidos));

    RECT r{};
    if (FAILED(::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        if (!::GetWindowRect(hwnd, &r)) return TRUE;
    }
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w < 64 || h < 64) return TRUE;

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);

    WindowInfo wi;
    wi.hwnd = hwnd;
    wi.titulo = wideParaUtf8(tituloW);
    wi.processo = nomeDoExecutavel(pid);
    wi.pid = static_cast<uint32_t>(pid);
    wi.largura = static_cast<uint32_t>(w);
    wi.altura = static_cast<uint32_t>(h);
    ctx->lista.push_back(std::move(wi));
    return TRUE;
}

}  // namespace

struct WindowCapture::Interno {
    HWND alvo = nullptr;
    ComPtr<ID3D11Device> dispositivo;
    ComPtr<ID3D11DeviceContext> contexto;

    HDC memDC = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ antigo = nullptr;
    void* bits = nullptr;

    ComPtr<ID3D11Texture2D> textura;
    uint32_t largura = 0;
    uint32_t altura = 0;
    bool ativa = false;

    void liberarBuffers() {
        if (memDC && antigo) {
            ::SelectObject(memDC, antigo);
            antigo = nullptr;
        }
        if (dib) {
            ::DeleteObject(dib);
            dib = nullptr;
        }
        if (memDC) {
            ::DeleteDC(memDC);
            memDC = nullptr;
        }
        bits = nullptr;
        textura.Reset();
        largura = 0;
        altura = 0;
    }

    bool garantirBuffers(uint32_t w, uint32_t h) {
        if (w == largura && h == altura && memDC && dib && textura) return true;
        liberarBuffers();

        HDC telaDC = ::GetDC(nullptr);
        memDC = ::CreateCompatibleDC(telaDC);
        ::ReleaseDC(nullptr, telaDC);
        if (!memDC) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(w);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(h);  // top-down BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        dib = ::CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib || !bits) {
            liberarBuffers();
            return false;
        }
        antigo = ::SelectObject(memDC, dib);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        // Sem BindFlags para máxima compatibilidade com VideoProcessor (AMD/NVIDIA/Intel)
        // e CopyResource/UpdateSubresource.
        desc.BindFlags = 0;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;

        const HRESULT hrCreate = dispositivo->CreateTexture2D(&desc, nullptr, &textura);
        if (FAILED(hrCreate)) {
            erro("WindowCapture: CreateTexture2D {}x{} falhou: {}", w, h, hr(hrCreate));
            liberarBuffers();
            return false;
        }

        largura = w;
        altura = h;
        return true;
    }
};

WindowCapture::WindowCapture() : d_(std::make_unique<Interno>()) {}
WindowCapture::~WindowCapture() { parar(); }

std::vector<WindowInfo> WindowCapture::listar(HWND ignorarHwnd) {
    EnumContext ctx;
    ctx.ignorar = ignorarHwnd;
    ::EnumWindows(callbackEnumJanelas, reinterpret_cast<LPARAM>(&ctx));
    return ctx.lista;
}

bool WindowCapture::iniciar(HWND alvo, ID3D11Device* dispositivo, ID3D11DeviceContext* contexto) {
    parar();
    if (!alvo || !::IsWindow(alvo) || !dispositivo || !contexto) return false;

    d_->alvo = alvo;
    d_->dispositivo = dispositivo;
    d_->contexto = contexto;
    d_->ativa = true;

    // Já captura o primeiro quadro para estabelecer largura/altura iniciais.
    return capturarQuadro() != nullptr;
}

void WindowCapture::parar() {
    d_->ativa = false;
    d_->alvo = nullptr;
    d_->liberarBuffers();
    d_->contexto.Reset();
    d_->dispositivo.Reset();
}

bool WindowCapture::ativa() const { return d_->ativa && d_->alvo && ::IsWindow(d_->alvo); }
HWND WindowCapture::janela() const { return d_->alvo; }
uint32_t WindowCapture::largura() const { return d_->largura; }
uint32_t WindowCapture::altura() const { return d_->altura; }

ID3D11Texture2D* WindowCapture::capturarQuadro() {
    if (!d_->ativa || !d_->alvo || !d_->dispositivo || !d_->contexto) return nullptr;
    if (!::IsWindow(d_->alvo)) {
        d_->ativa = false;
        return nullptr;
    }
    if (::IsIconic(d_->alvo)) {
        // Mantém o último quadro válido enquanto a janela estiver minimizada.
        return d_->textura.Get();
    }

    RECT wr{};
    if (!::GetWindowRect(d_->alvo, &wr)) return d_->textura.Get();
    const int rw = wr.right - wr.left;
    const int rh = wr.bottom - wr.top;
    if (rw < 2 || rh < 2) return d_->textura.Get();

    const uint32_t w = static_cast<uint32_t>(rw);
    const uint32_t h = static_cast<uint32_t>(rh);
    if (!d_->garantirBuffers(w, h)) return nullptr;

    BOOL ok = ::PrintWindow(d_->alvo, d_->memDC, PW_RENDERFULLCONTENT);
    if (!ok) {
        HDC wdc = ::GetWindowDC(d_->alvo);
        if (wdc) {
            ok = ::BitBlt(d_->memDC, 0, 0, rw, rh, wdc, 0, 0, SRCCOPY | CAPTUREBLT);
            ::ReleaseDC(d_->alvo, wdc);
        }
    }
    if (!ok) return d_->textura.Get();

    d_->contexto->UpdateSubresource(d_->textura.Get(), 0, nullptr, d_->bits, w * 4, 0);
    return d_->textura.Get();
}

}  // namespace gl
