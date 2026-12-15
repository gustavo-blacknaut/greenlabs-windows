#pragma once

// Ícones desenhados, não escritos.
//
// A primeira versão usava caracteres - ⚙, ✕, ▣, ✓. Depender de glifo é depender
// de a fonte instalada ter aquele ponto de código: quando não tem, o Windows
// desenha o retângulo vazio, e foi o que apareceu no lugar da engrenagem. Os
// que existem também não ajudam muito, porque cada fonte desenha o seu com um
// peso e um tamanho diferentes, e ao lado de um ícone desenhado eles ficam
// grandes demais ou tortos.
//
// Traço, raio e proporção iguais em todos: são duas linhas, um retângulo e um
// círculo cada. O Direct2D já desenha os três com antialiasing, e nada disso
// depende de fonte nenhuma.
//
// Todos recebem o RETÂNGULO em que devem caber e se centram nele, para quem
// chama não precisar fazer conta.

#include <d2d1.h>

#include <cmath>

#include "ui/Renderizador.h"

namespace gl::icone {

// O tamanho de desenho dentro da área recebida. Os ícones da interface são
// pequenos; deixar folga em volta é o que os faz parecer alinhados com o texto.
inline D2D1_RECT_F encaixar(const D2D1_RECT_F& area, float lado) {
    const float cx = (area.left + area.right) / 2;
    const float cy = (area.top + area.bottom) / 2;
    const float meio = lado / 2;
    return D2D1::RectF(cx - meio, cy - meio, cx + meio, cy + meio);
}

/// Um X, para fechar.
inline void fechar(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                   float lado = 11.0f, float traco = 1.6f) {
    const auto a = encaixar(area, lado);
    r.linha(a.left, a.top, a.right, a.bottom, cor, traco);
    r.linha(a.right, a.top, a.left, a.bottom, cor, traco);
}

/// Um traço, para minimizar.
inline void minimizar(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                      float lado = 11.0f, float traco = 1.6f) {
    const auto a = encaixar(area, lado);
    const float meio = (a.top + a.bottom) / 2;
    r.linha(a.left, meio, a.right, meio, cor, traco);
}

/// Um quadrado, para maximizar.
inline void maximizar(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                      float lado = 10.0f, float traco = 1.4f) {
    r.contorno(encaixar(area, lado), cor, 2, traco);
}

/// Dois quadrados sobrepostos, para restaurar o tamanho.
inline void restaurar(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                      float lado = 10.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    r.contorno(D2D1::RectF(a.left, a.top + 3, a.right - 3, a.bottom), cor, 2, traco);
    r.contorno(D2D1::RectF(a.left + 3, a.top, a.right, a.bottom - 3), cor, 2, traco);
}

/// Um visto, para o que está escolhido.
inline void visto(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                  float lado = 11.0f, float traco = 2.0f) {
    const auto a = encaixar(area, lado);
    const float meioX = a.left + (a.right - a.left) * 0.40f;
    const float baixo = a.bottom - 1;
    r.linha(a.left, a.top + (a.bottom - a.top) * 0.55f, meioX, baixo, cor, traco);
    r.linha(meioX, baixo, a.right, a.top + 1, cor, traco);
}

/// Um monitor: retângulo com pezinho.
inline void monitor(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                    float lado = 14.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    const float altura = (a.bottom - a.top) * 0.72f;
    r.contorno(D2D1::RectF(a.left, a.top, a.right, a.top + altura), cor, 2, traco);
    const float meio = (a.left + a.right) / 2;
    r.linha(meio, a.top + altura, meio, a.bottom, cor, traco);
    r.linha(meio - 3, a.bottom, meio + 3, a.bottom, cor, traco);
}

/// Duas pessoas: dois círculos, um atrás do outro.
inline void pessoas(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                    float lado = 14.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    const float d = (a.bottom - a.top) * 0.62f;
    r.contorno(D2D1::RectF(a.left, a.top + 1, a.left + d, a.top + 1 + d), cor, d / 2, traco);
    r.contorno(D2D1::RectF(a.right - d, a.top + 3, a.right, a.top + 3 + d), cor, d / 2, traco);
}

/// Uma câmera: retângulo com o bico apontando para a direita.
inline void camera(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                   float lado = 14.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    const float altura = (a.bottom - a.top) * 0.62f;
    const float topo = a.top + ((a.bottom - a.top) - altura) / 2;
    const float corpoDireita = a.left + (a.right - a.left) * 0.66f;
    r.contorno(D2D1::RectF(a.left, topo, corpoDireita, topo + altura), cor, 2, traco);
    r.linha(corpoDireita + 1, topo + altura * 0.35f, a.right, topo, cor, traco);
    r.linha(corpoDireita + 1, topo + altura * 0.65f, a.right, topo + altura, cor, traco);
    r.linha(a.right, topo, a.right, topo + altura, cor, traco);
}

/// Uma engrenagem: um anel com oito dentes curtos para fora.
///
/// A primeira versão punha quatro bolinhas nos quatro lados do anel, e o
/// resultado lia como losango, não como engrenagem - as bolinhas ficavam fora
/// do anel e eram a única coisa que se via. Dentes são traços curtos saindo da
/// borda, e oito bastam para o olho fechar a forma nesse tamanho.
inline void engrenagem(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                       float lado = 16.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float cx = (a.left + a.right) / 2;
    const float cy = (a.top + a.bottom) / 2;
    const float raio = (a.right - a.left) / 2;

    const float anel = raio * 0.60f;
    r.contorno(D2D1::RectF(cx - anel, cy - anel, cx + anel, cy + anel), cor, anel, traco);

    // Oito dentes, do anel até a borda.
    for (int i = 0; i < 8; ++i) {
        const float ang = static_cast<float>(i) * 0.7853981634f;  // 45 graus
        const float sx = cx + std::cos(ang) * anel;
        const float sy = cy + std::sin(ang) * anel;
        const float ex = cx + std::cos(ang) * raio;
        const float ey = cy + std::sin(ang) * raio;
        r.linha(sx, sy, ex, ey, cor, traco + 0.4f);
    }

    // O furo do meio, para não virar um sol.
    const float furo = raio * 0.24f;
    r.contorno(D2D1::RectF(cx - furo, cy - furo, cx + furo, cy + furo), cor, furo, traco);
}

/// Uma porta com a seta saindo, para sair da sala.
inline void porta(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                  float lado = 15.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float meio = (a.top + a.bottom) / 2;

    // A porta: três lados, aberta para a direita, por onde a seta sai.
    const float batenteDireita = a.left + (a.right - a.left) * 0.52f;
    r.linha(batenteDireita, a.top, a.left, a.top, cor, traco);
    r.linha(a.left, a.top, a.left, a.bottom, cor, traco);
    r.linha(a.left, a.bottom, batenteDireita, a.bottom, cor, traco);

    // A seta saindo.
    const float pontaX = a.right;
    const float caudaX = a.left + (a.right - a.left) * 0.42f;
    r.linha(caudaX, meio, pontaX, meio, cor, traco);
    r.linha(pontaX - 4, meio - 4, pontaX, meio, cor, traco);
    r.linha(pontaX - 4, meio + 4, pontaX, meio, cor, traco);
}

/// Um monitor com ondas saindo, para transmitir.
inline void transmitir(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                       float lado = 16.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float largura = (a.right - a.left) * 0.62f;
    const float altura = (a.bottom - a.top) * 0.68f;
    const float topo = a.top + ((a.bottom - a.top) - altura) / 2;

    r.contorno(D2D1::RectF(a.left, topo, a.left + largura, topo + altura), cor, 2, traco);
    const float meioX = a.left + largura / 2;
    r.linha(meioX, topo + altura, meioX, a.bottom, cor, traco);

    // Duas ondas à direita, como as de sinal.
    const float cy = topo + altura / 2;
    for (int i = 0; i < 2; ++i) {
        const float x = a.left + largura + 2 + static_cast<float>(i) * 3.5f;
        const float h = 2.5f + static_cast<float>(i) * 2.5f;
        r.linha(x, cy - h, x + 1.5f, cy, cor, traco);
        r.linha(x + 1.5f, cy, x, cy + h, cor, traco);
    }
}

/// Um quadro só: a divisão simples do palco.
inline void umQuadro(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                     float lado = 13.0f, float traco = 1.4f) {
    r.contorno(encaixar(area, lado), cor, 2, traco);
}

/// Dois quadros lado a lado.
inline void doisQuadros(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                        float lado = 13.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    const float meio = (a.left + a.right) / 2;
    r.contorno(D2D1::RectF(a.left, a.top, meio - 1, a.bottom), cor, 1.5f, traco);
    r.contorno(D2D1::RectF(meio + 1, a.top, a.right, a.bottom), cor, 1.5f, traco);
}

/// Quatro quadros em grade.
inline void quatroQuadros(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                          float lado = 13.0f, float traco = 1.3f) {
    const auto a = encaixar(area, lado);
    const float meioX = (a.left + a.right) / 2;
    const float meioY = (a.top + a.bottom) / 2;
    r.contorno(D2D1::RectF(a.left, a.top, meioX - 1, meioY - 1), cor, 1.5f, traco);
    r.contorno(D2D1::RectF(meioX + 1, a.top, a.right, meioY - 1), cor, 1.5f, traco);
    r.contorno(D2D1::RectF(a.left, meioY + 1, meioX - 1, a.bottom), cor, 1.5f, traco);
    r.contorno(D2D1::RectF(meioX + 1, meioY + 1, a.right, a.bottom), cor, 1.5f, traco);
}

/// Uma tomada, para entrar na sala.
inline void tomada(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                   float lado = 14.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float meioY = (a.top + a.bottom) / 2;
    const float corpo = a.left + (a.right - a.left) * 0.58f;
    r.contorno(D2D1::RectF(a.left + 3, a.top + 2, corpo, a.bottom - 2), cor, 3, traco);
    r.linha(a.left + 3, meioY, a.left, meioY, cor, traco);
    r.linha(corpo, meioY - 3, a.right, meioY - 3, cor, traco);
    r.linha(corpo, meioY + 3, a.right, meioY + 3, cor, traco);
}

/// Setas para fora, para expandir.
inline void expandir(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                     float lado = 12.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float t = 4;
    // Canto de cima à esquerda e de baixo à direita, como um "abrir".
    r.linha(a.left, a.top, a.left + t, a.top, cor, traco);
    r.linha(a.left, a.top, a.left, a.top + t, cor, traco);
    r.linha(a.right, a.bottom, a.right - t, a.bottom, cor, traco);
    r.linha(a.right, a.bottom, a.right, a.bottom - t, cor, traco);
    r.linha(a.left + 1, a.top + 1, a.right - 1, a.bottom - 1, cor, traco);
}

/// Setas para dentro, para voltar do tamanho cheio.
inline void encolher(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                     float lado = 12.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float t = 4;
    const float cx = (a.left + a.right) / 2;
    const float cy = (a.top + a.bottom) / 2;
    r.linha(cx - t, cy - t, cx, cy - t, cor, traco);
    r.linha(cx - t, cy - t, cx - t, cy, cor, traco);
    r.linha(cx + t, cy + t, cx, cy + t, cor, traco);
    r.linha(cx + t, cy + t, cx + t, cy, cor, traco);
    r.linha(a.left, a.top, cx - t, cy - t, cor, traco);
    r.linha(a.right, a.bottom, cx + t, cy + t, cor, traco);
}

/// Um quadrado cheio, para parar.
inline void parar(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                  float lado = 11.0f) {
    r.retangulo(encaixar(area, lado), cor, 2);
}

/// Um ponto cheio, para "ao vivo".
inline void aoVivo(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                   float lado = 7.0f) {
    r.retangulo(encaixar(area, lado), cor, lado / 2);
}

/// Alto-falante (com ondas ou cortado quando mudo).
inline void som(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                bool mutado = false, float lado = 14.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float cy = (a.top + a.bottom) / 2.0f;
    const float caixaDir = a.left + lado * 0.30f;
    const float coneDir = a.left + lado * 0.58f;

    // Corpo do alto-falante
    r.contorno(D2D1::RectF(a.left, cy - lado * 0.18f, caixaDir, cy + lado * 0.18f), cor, 1.0f, traco);
    r.linha(caixaDir, cy - lado * 0.18f, coneDir, a.top + 1.0f, cor, traco);
    r.linha(caixaDir, cy + lado * 0.18f, coneDir, a.bottom - 1.0f, cor, traco);
    r.linha(coneDir, a.top + 1.0f, coneDir, a.bottom - 1.0f, cor, traco);

    if (mutado) {
        r.linha(coneDir + 2.5f, cy - 3.5f, a.right, cy + 3.5f, cor, traco);
        r.linha(a.right, cy - 3.5f, coneDir + 2.5f, cy + 3.5f, cor, traco);
    } else {
        const float w1 = coneDir + 2.5f;
        r.linha(w1, cy - 2.5f, w1 + 1.5f, cy, cor, traco);
        r.linha(w1 + 1.5f, cy, w1, cy + 2.5f, cor, traco);
        const float w2 = coneDir + 5.2f;
        r.linha(w2, cy - 4.5f, w2 + 1.8f, cy, cor, traco);
        r.linha(w2 + 1.8f, cy, w2, cy + 4.5f, cor, traco);
    }
}

/// Uma janela de aplicativo (retângulo com barra de título).
inline void janela(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                   float lado = 14.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    r.contorno(a, cor, 2.0f, traco);
    const float barraY = a.top + lado * 0.28f;
    r.linha(a.left, barraY, a.right, barraY, cor, traco);
}

/// Um olho (ou olho cortado quando oculto), para mostrar/ocultar prévia.
inline void olho(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                 bool oculto = false, float lado = 14.0f, float traco = 1.4f) {
    const auto a = encaixar(area, lado);
    const float cx = (a.left + a.right) * 0.5f;
    const float cy = (a.top + a.bottom) * 0.5f;
    const float ry = lado * 0.28f;
    r.contorno(D2D1::RectF(a.left, cy - ry, a.right, cy + ry), cor, ry, traco);
    const float pupila = lado * 0.14f;
    r.retangulo(D2D1::RectF(cx - pupila, cy - pupila, cx + pupila, cy + pupila), cor, pupila);
    if (oculto) {
        r.linha(a.left + 1.0f, a.bottom - 1.0f, a.right - 1.0f, a.top + 1.0f, cor, traco + 0.2f);
    }
}

/// Um elo de corrente, para copiar link de convite.
inline void link(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                 float lado = 14.0f, float traco = 1.5f) {
    const auto a = encaixar(area, lado);
    const float cy = (a.top + a.bottom) * 0.5f;
    const float h = lado * 0.24f;
    const float w = lado * 0.44f;
    r.contorno(D2D1::RectF(a.left, cy - h, a.left + w, cy + h), cor, h, traco);
    r.contorno(D2D1::RectF(a.right - w, cy - h, a.right, cy + h), cor, h, traco);
    r.linha(a.left + w - 2.0f, cy, a.right - w + 2.0f, cy, cor, traco);
}

/// Uma estrela (cheia ou vazada), para marcar servidor padrão.
inline void estrela(Renderizador& r, const D2D1_RECT_F& area, const D2D1_COLOR_F& cor,
                    bool cheia = false, float lado = 13.0f, float traco = 1.3f) {
    const auto a = encaixar(area, lado);
    const float cx = (a.left + a.right) * 0.5f;
    const float cy = (a.top + a.bottom) * 0.5f;
    const float rExt = lado * 0.48f;
    const float rInt = lado * 0.21f;
    float px[10], py[10];
    for (int i = 0; i < 10; ++i) {
        const float ang = -1.5707963f + static_cast<float>(i) * 0.6283185f;
        const float rad = (i % 2 == 0) ? rExt : rInt;
        px[i] = cx + std::cos(ang) * rad;
        py[i] = cy + std::sin(ang) * rad;
    }
    for (int i = 0; i < 10; ++i) {
        const int next = (i + 1) % 10;
        r.linha(px[i], py[i], px[next], py[next], cor, cheia ? traco + 0.7f : traco);
    }
    if (cheia) {
        r.retangulo(D2D1::RectF(cx - rInt * 0.85f, cy - rInt * 0.85f,
                                cx + rInt * 0.85f, cy + rInt * 0.85f),
                    cor, rInt * 0.85f);
    }
}

}  // namespace gl::icone
