#pragma once

// Desenho da interface: Direct3D 11 para o vídeo, Direct2D e DirectWrite para
// o resto.
//
// Todos vêm no Windows SDK, então a interface não custa uma dependência nova -
// a mesma regra que vale para a captura e o encoder. E o vídeo capturado já é
// uma textura D3D11: pintá-la aqui é uma cópia dentro da própria GPU, sem
// passar pela memória principal.

#include <d2d1_1.h>
#include <dwrite.h>

#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11Texture2D;
struct HWND__;
using HWND = HWND__*;

namespace gl {

enum class Fonte { Titulo, Subtitulo, Corpo, Pequena, Botao };

class Renderizador {
public:
    Renderizador();
    ~Renderizador();

    Renderizador(const Renderizador&) = delete;
    Renderizador& operator=(const Renderizador&) = delete;

    bool iniciar(HWND janela, ID3D11Device* dispositivo);

    // Solta tudo que depende do dispositivo D3D11 e da janela.
    //
    // Precisa ser chamado ANTES de destruir o dispositivo da captura: o DXGI
    // permite uma cadeia de troca por janela, e recriar sem soltar a anterior
    // falha em silêncio. Pior, a cadeia continuaria apontando para um
    // dispositivo que já morreu.
    void liberar();

    // Qual dispositivo está em uso, para quem chama saber se precisa recriar.
    ID3D11Device* dispositivo() const;
    void redimensionar(uint32_t largura, uint32_t altura);

    // Verdadeiro depois que o Windows reiniciou a GPU. A partir daí nenhuma
    // chamada ao dispositivo antigo funciona, e quem desenha precisa saber.
    bool dispositivoPerdido() const;

    void comecarQuadro();
    void terminarQuadro();

    float escala() const;
    float largura() const;
    float altura() const;

    void limpar(const D2D1_COLOR_F& cor);
    void fundoAmbiente();
    void retangulo(const D2D1_RECT_F& area, const D2D1_COLOR_F& cor, float raio = 0.0f);
    void contorno(const D2D1_RECT_F& area, const D2D1_COLOR_F& cor, float raio = 0.0f,
                  float espessura = 1.0f);

    // Limita o desenho a um retângulo. Todo recortar precisa do seu
    // soltarRecorte no mesmo quadro.
    void recortar(const D2D1_RECT_F& area);
    void soltarRecorte();
    void linha(float x1, float y1, float x2, float y2, const D2D1_COLOR_F& cor,
               float espessura = 1.0f);

    void texto(const std::wstring& conteudo, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
               Fonte fonte = Fonte::Corpo, DWRITE_TEXT_ALIGNMENT alinhamento = DWRITE_TEXT_ALIGNMENT_LEADING);
    float larguraDoTexto(const std::wstring& conteudo, Fonte fonte);

    // Desenha uma textura de vídeo encaixada na área, mantendo a proporção.
    // A textura precisa ser do mesmo dispositivo D3D11.
    //
    // Passar nullptr redesenha o último quadro recebido. A duplicação de área de
    // trabalho só entrega quadro quando a tela muda, então na maior parte dos
    // instantes não há nada novo - e apagar a imagem nesses instantes fazia a
    // prévia piscar sem parar.
    // A chave separa as imagens: "previa" para a propria tela, e o id da faixa
    // para cada pessoa transmitindo. Sem ela havia um cache so, e mostrar duas
    // telas ao mesmo tempo era impossivel - a segunda sobrescrevia a primeira a
    // cada quadro.
    void video(const std::string& chave, ID3D11Texture2D* textura, const D2D1_RECT_F& area,
               float zoom = 1.0f, float panX = 0.0f, float panY = 0.0f);
    void miniatura(const std::string& chave, ID3D11Texture2D* textura, const D2D1_RECT_F& area);

    // Houve algum quadro para esta chave.
    bool temQuadro(const std::string& chave) const;

    // Onde o video foi desenhado de fato, ja com a proporcao encaixada. Vazio
    // enquanto nao houver quadro nenhum.
    D2D1_RECT_F areaDoVideo(const std::string& chave) const;

    // Desenha a logo, que vem embutida no próprio executável. Encaixa na área
    // mantendo a proporção.
    void logo(const D2D1_RECT_F& area, float opacidade = 1.0f);

    // Solta a imagem de uma chave que nao existe mais - alguem que parou de
    // transmitir. Sem isto a textura e o bitmap ficariam vivos para sempre.
    void esquecerVideo(const std::string& chave);

private:

    struct Interno;
    std::unique_ptr<Interno> d_;
};

}  // namespace gl
