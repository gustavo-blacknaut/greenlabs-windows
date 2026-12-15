#pragma once

// Paleta e medidas da interface — design fiel ao greenlabs-desktop.

#include <d2d1.h>

namespace gl::tema {

// D2D trabalha com componentes de 0 a 1; os comentários guardam o valor
// original em hexadecimal.
constexpr D2D1_COLOR_F cor(uint32_t rgb, float alfa = 1.0f) {
    return D2D1_COLOR_F{
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alfa,
    };
}

// Paleta dark-glass do greenlabs-desktop
inline constexpr D2D1_COLOR_F kFundo          = cor(0x05070A);          // --canvas
inline constexpr D2D1_COLOR_F kTexto          = cor(0xF4FFF8);          // --text-primary
inline constexpr D2D1_COLOR_F kVerde          = cor(0x37FF94);          // --green
inline constexpr D2D1_COLOR_F kVerdeForte     = cor(0x20CA73);          // CTA emerald
inline constexpr D2D1_COLOR_F kVerdeSuave     = cor(0x0D2B1F, 0.92f);   // --green-soft
inline constexpr D2D1_COLOR_F kVerdeLinha     = cor(0x37FF94, 0.36f);   // --green-line
inline constexpr D2D1_COLOR_F kAzul           = cor(0x53A8FF);          // --blue
inline constexpr D2D1_COLOR_F kAzulSuave      = cor(0x0E223B, 0.92f);   // --blue-soft
inline constexpr D2D1_COLOR_F kAzulLinha      = cor(0x53A8FF, 0.38f);   // --blue-line
inline constexpr D2D1_COLOR_F kPainel         = cor(0x0C1018, 0.88f);   // dark-glass surface
inline constexpr D2D1_COLOR_F kFundoModal     = cor(0x0F1520, 0.98f);   // --card / modal
inline constexpr D2D1_COLOR_F kPainel2        = cor(0xFFFFFF, 0.045f);  // subtle glass surface
inline constexpr D2D1_COLOR_F kPainel3        = cor(0xFFFFFF, 0.085f);  // subtle glass hover
inline constexpr D2D1_COLOR_F kLinha          = cor(0xFFFFFF, 0.085f);  // crisp hairline border
inline constexpr D2D1_COLOR_F kLinhaForte     = cor(0xFFFFFF, 0.20f);   // strong hover border
inline constexpr D2D1_COLOR_F kApagado        = cor(0x94A3B8);          // --text-secondary
inline constexpr D2D1_COLOR_F kVermelho       = cor(0xFF4D5A);          // --danger
inline constexpr D2D1_COLOR_F kVermelhoSuave  = cor(0x2D1218, 0.92f);   // --danger-soft
inline constexpr D2D1_COLOR_F kVermelhoLinha  = cor(0xFF4D5A, 0.42f);   // --danger-line
inline constexpr D2D1_COLOR_F kAmarelo        = cor(0xF59E0B);          // --amber
inline constexpr D2D1_COLOR_F kSombraModal    = cor(0x020407, 0.86f);   // modal backdrop
inline constexpr D2D1_COLOR_F kTransparente   = cor(0x000000, 0.0f);

// Barra de título sem moldura.
inline constexpr float kAlturaTitulo = 36.0f;
inline constexpr float kLarguraBotaoTitulo = 46.0f;

// A barra de acoes, o cartao logo abaixo da barra de titulo.
inline constexpr float kAlturaAcoes = 54.0f;

inline constexpr float kRaioCartao = 16.0f;
inline constexpr float kRaioBotao = 10.0f;
inline constexpr float kEspaco = 12.0f;
inline constexpr float kLarguraPainelLateral = 320.0f;

}  // namespace gl::tema
