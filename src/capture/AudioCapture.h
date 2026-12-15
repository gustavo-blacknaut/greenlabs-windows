#pragma once

// Captura de audio do sistema com bloqueio garantido de GreenLabs + lista de exclusao.
//
// O WASAPI Process Loopback aceita apenas UM TargetProcessId em modo EXCLUDE.
// Por isso, no modo "Tudo, menos Discord/lista", usamos um mixer dinamico
// multi-sessao em modo INCLUDE:
//   - Enumera periodicamente as sessoes de audio ativas no dispositivo padrao
//   - Bloqueia INCONDICIONALMENTE qualquer instancia do GreenLabs (exe/caminho/PID)
//   - Bloqueia todos os aplicativos em appsExcluidos (e suas arvores)
//   - Abre um cliente INCLUDE (48 kHz estereo float32) por raiz permitida
//   - Mixa em ticks monotonicos de 10 ms (480 quadros) com soft-clip [-1, 1]
//   - Quando nenhum app permitido esta tocando, entrega silencio limpo (NUNCA
//     cai em loopback do sistema sem filtro que vazaria Discord ou GreenLabs)
//
// No modo "So um programa" / janela unica, usa uma unica sessao INCLUDE
// orientada a eventos (recusando qualquer processo GreenLabs).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gl {

struct FormatoAudio {
    uint32_t taxaAmostragem = 48000;
    uint32_t canais = 2;
};

class AudioCapture {
public:
    // Chamado na thread de audio com dados float32 intercalados (L,R,L,R...) a
    // 48 kHz estereo. Os dados valem apenas durante a chamada.
    //
    // Roda em thread de tempo real. Nao alocar, nao travar, nao fazer E/S aqui.
    using Consumidor = std::function<void(const float* intercalado, uint32_t quadros)>;

    AudioCapture();
    ~AudioCapture();

    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Modo exclusao ("Tudo, menos Discord" + qualquer lista de apps excluidos):
    // bloqueia SEMPRE todos os processos GreenLabs alem de appsExcluidos.
    bool iniciarExcluindo(const std::vector<std::wstring>& appsExcluidos, Consumidor consumidor);
    bool iniciarExcluindo(const std::vector<std::string>& appsExcluidos, Consumidor consumidor);

    // Modo inclusao unica ("So um programa" / captura de janela unica):
    // captura apenas a arvore de pidAlvo; recusa se pidAlvo for GreenLabs.
    bool iniciarIncluindo(uint32_t pidAlvo, Consumidor consumidor);

    // Compatibilidade com chamadas legadas:
    // incluirApenas=true -> iniciarIncluindo(pidAlvo, consumidor)
    // incluirApenas=false -> iniciarExcluindo({}, consumidor) (ainda bloqueia todo GreenLabs)
    bool iniciar(uint32_t pidAlvo, Consumidor consumidor, bool incluirApenas = false);

    void parar();

    bool ativo() const;
    FormatoAudio formato() const;
    uint32_t pidExcluido() const;
    bool modoInclusao() const;
    bool usandoFallback() const;
    size_t sessoesAtivas() const;
    uint64_t pacotesCapturados() const;
    std::string ultimoErro() const;

    // Quadros descartados pelo WASAPI por descontinuidade. Deve ficar em zero.
    uint64_t quadrosComFalha() const;

private:
    struct Interno;
    std::unique_ptr<Interno> d_;
};

}  // namespace gl
