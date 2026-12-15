#pragma once

// Captura de janela individual sem borda amarela (Win10 & Win11).
//
// Usa PrintWindow com PW_RENDERFULLCONTENT (captura janelas aceleradas por
// hardware como Chrome, Discord, Electron e jogos/DirectX) para uma DIB section
// reutilizada e envia para uma textura D3D11 BGRA reutilizada via
// UpdateSubresource — zero alocação por quadro, só realoca se a janela mudar
// de tamanho.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct HWND__;
using HWND = HWND__*;

namespace gl {

struct WindowInfo {
    HWND hwnd = nullptr;
    std::string titulo;
    std::string processo;
    uint32_t pid = 0;
    uint32_t largura = 0;
    uint32_t altura = 0;
};

class WindowCapture {
public:
    WindowCapture();
    ~WindowCapture();

    WindowCapture(const WindowCapture&) = delete;
    WindowCapture& operator=(const WindowCapture&) = delete;

    // Lista janelas visíveis de aplicativos de nível superior, filtrando
    // janelas ocultas/cloaked/tool/minimizadas e a própria janela do GreenLabs.
    static std::vector<WindowInfo> listar(HWND ignorarHwnd = nullptr);

    bool iniciar(HWND alvo, ID3D11Device* dispositivo, ID3D11DeviceContext* contexto);
    void parar();

    bool ativa() const;
    HWND janela() const;
    uint32_t largura() const;
    uint32_t altura() const;

    // Captura o quadro atual da janela para a textura D3D11 BGRA reutilizada.
    // Devolve nullptr apenas se a janela foi fechada ou não pôde ser capturada.
    ID3D11Texture2D* capturarQuadro();

private:
    struct Interno;
    std::unique_ptr<Interno> d_;
};

}  // namespace gl
