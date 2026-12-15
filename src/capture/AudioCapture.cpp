#include "capture/AudioCapture.h"

#include <windows.h>

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "capture/ProcessTree.h"
#include "util/Log.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

using Microsoft::WRL::ComPtr;

namespace gl {
namespace {

std::wstring utf8ParaW(const std::string& texto) {
    if (texto.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, texto.c_str(), -1, nullptr, 0);
    std::wstring saida(n > 1 ? static_cast<size_t>(n - 1) : 0, L'\0');
    if (n > 1) ::MultiByteToWideChar(CP_UTF8, 0, texto.c_str(), -1, saida.data(), n);
    return saida;
}

std::string wParaUtf8(const std::wstring& texto) {
    if (texto.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, texto.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string saida(n > 1 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) {
        ::WideCharToMultiByte(CP_UTF8, 0, texto.c_str(), -1, saida.data(), n, nullptr, nullptr);
    }
    return saida;
}

// Soft-clipping suave com continuidade C1 em +/-0.9 para evitar distorcao dura
// quando varios aplicativos tocam juntos, garantindo saida sempre em [-1.0, 1.0].
inline float limitarAmostra(float x) {
    if (!std::isfinite(x)) return 0.0f;
    if (x >= -0.9f && x <= 0.9f) return x;
    const float sinal = x < 0.0f ? -1.0f : 1.0f;
    const float excesso = std::fabs(x) - 0.9f;
    const float comprimido = 0.9f + 0.1f * std::tanh(excesso * 10.0f);
    return sinal * (std::min)(1.0f, comprimido);
}

// ActivateAudioInterfaceAsync exige um handler agile. FtmBase entrega o
// marshaler free-threaded, que e o que torna o objeto agile.
class HandlerAtivacao
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          Microsoft::WRL::FtmBase,
          IActivateAudioInterfaceCompletionHandler> {
public:
    HandlerAtivacao() {
        pronto_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~HandlerAtivacao() {
        if (pronto_) ::CloseHandle(pronto_);
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operacao) override {
        HRESULT resultadoAtivacao = S_OK;
        ComPtr<IUnknown> desconhecido;

        HRESULT resultado = operacao->GetActivateResult(&resultadoAtivacao, &desconhecido);
        if (SUCCEEDED(resultado)) resultado = resultadoAtivacao;
        if (SUCCEEDED(resultado)) resultado = desconhecido.As(&cliente);

        resultadoFinal = resultado;
        if (pronto_) ::SetEvent(pronto_);
        return S_OK;
    }

    bool esperar(DWORD milissegundos, HANDLE eventoParar = nullptr) const {
        if (!pronto_) return false;
        if (eventoParar) {
            HANDLE eventos[2] = {eventoParar, pronto_};
            const DWORD r = ::WaitForMultipleObjects(2, eventos, FALSE, milissegundos);
            return r == WAIT_OBJECT_0 + 1;
        }
        return ::WaitForSingleObject(pronto_, milissegundos) == WAIT_OBJECT_0;
    }

    ComPtr<IAudioClient> cliente;
    HRESULT resultadoFinal = E_FAIL;

private:
    HANDLE pronto_ = nullptr;
};

WAVEFORMATEX criarFormatoPadrao(const FormatoAudio& fmt) {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = static_cast<WORD>(fmt.canais);
    wf.nSamplesPerSec = fmt.taxaAmostragem;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = static_cast<WORD>(wf.nChannels * wf.wBitsPerSample / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    wf.cbSize = 0;
    return wf;
}

// Cliente individual de captura INCLUDE para uma arvore de processo permitida,
// com ring buffer pre-alocado para zero alocacoes na thread de audio em tempo real.
struct ClienteSessao {
    static constexpr uint32_t kCapQuadros = 4800;  // 100 ms @ 48 kHz
    static constexpr uint32_t kCapAmostras = kCapQuadros * 2;

    uint32_t pid = 0;
    std::string nome;
    ComPtr<IAudioClient> cliente;
    ComPtr<IAudioCaptureClient> captura;
    HANDLE eventoDummy = nullptr;

    std::vector<float> anel;
    uint32_t leitura = 0;
    uint32_t escrita = 0;
    uint32_t quadrosNoAnel = 0;

    bool preparado = false;
    uint32_t ticksSemPacote = 0;
    bool falhou = false;

    ClienteSessao() : anel(kCapAmostras, 0.0f) {}
    ~ClienteSessao() {
        if (cliente) cliente->Stop();
        captura.Reset();
        cliente.Reset();
        if (eventoDummy) {
            ::CloseHandle(eventoDummy);
            eventoDummy = nullptr;
        }
    }

    ClienteSessao(const ClienteSessao&) = delete;
    ClienteSessao& operator=(const ClienteSessao&) = delete;

    void empurrar(const float* dados, uint32_t quadros, bool mudo) {
        if (quadros == 0) return;

        if (quadros >= kCapQuadros) {
            const uint32_t pular = quadros - kCapQuadros;
            leitura = 0;
            escrita = 0;
            quadrosNoAnel = 0;
            if (dados && !mudo) dados += static_cast<size_t>(pular) * 2;
            quadros = kCapQuadros;
        }

        if (quadrosNoAnel + quadros > kCapQuadros) {
            const uint32_t excesso = (quadrosNoAnel + quadros) - kCapQuadros;
            leitura = (leitura + excesso) % kCapQuadros;
            quadrosNoAnel -= excesso;
        }

        const uint32_t primeira = (std::min)(quadros, kCapQuadros - escrita);
        const uint32_t segunda = quadros - primeira;

        if (mudo || !dados) {
            std::fill_n(anel.data() + static_cast<size_t>(escrita) * 2,
                        static_cast<size_t>(primeira) * 2, 0.0f);
            if (segunda > 0) {
                std::fill_n(anel.data(), static_cast<size_t>(segunda) * 2, 0.0f);
            }
        } else {
            std::memcpy(anel.data() + static_cast<size_t>(escrita) * 2, dados,
                        static_cast<size_t>(primeira) * 2 * sizeof(float));
            if (segunda > 0) {
                std::memcpy(anel.data(), dados + static_cast<size_t>(primeira) * 2,
                            static_cast<size_t>(segunda) * 2 * sizeof(float));
            }
        }

        escrita = (escrita + quadros) % kCapQuadros;
        quadrosNoAnel += quadros;
    }

    void descartarMaisAntigosAte(uint32_t alvoQuadros) {
        if (quadrosNoAnel <= alvoQuadros) return;
        const uint32_t excesso = quadrosNoAnel - alvoQuadros;
        leitura = (leitura + excesso) % kCapQuadros;
        quadrosNoAnel = alvoQuadros;
    }

    void somarEAdiantar(float* destino, uint32_t quadros) {
        const uint32_t n = (std::min)(quadros, quadrosNoAnel);
        if (n == 0) return;

        const uint32_t primeira = (std::min)(n, kCapQuadros - leitura);
        const uint32_t segunda = n - primeira;

        const float* p1 = anel.data() + static_cast<size_t>(leitura) * 2;
        const size_t a1 = static_cast<size_t>(primeira) * 2;
        for (size_t i = 0; i < a1; ++i) destino[i] += p1[i];

        if (segunda > 0) {
            const float* p2 = anel.data();
            const size_t a2 = static_cast<size_t>(segunda) * 2;
            for (size_t i = 0; i < a2; ++i) destino[a1 + i] += p2[i];
        }

        leitura = (leitura + n) % kCapQuadros;
        quadrosNoAnel -= n;
    }
};

}  // namespace

struct AudioCapture::Interno {
    // Modo inclusao unica ("So um programa" / janela unica)
    ComPtr<IAudioClient> clienteUnico;
    ComPtr<IAudioCaptureClient> capturaUnica;
    HANDLE eventoAudio = nullptr;

    // Modo mixer multi-sessao INCLUDE ("Tudo, menos Discord/lista" + zero GreenLabs)
    bool modoMixer = false;
    std::vector<std::wstring> appsExcluidos;
    std::string resumoExcluidosLog;
    std::mutex travaMixer;
    std::map<uint32_t, std::unique_ptr<ClienteSessao>> sessoes;
    std::atomic<size_t> sessoesAtivasContagem{0};
    std::thread threadScanner;

    HANDLE eventoParar = nullptr;
    std::thread thread;

    std::atomic<bool> rodando{false};
    std::atomic<uint64_t> quadrosComFalha{0};
    std::atomic<uint64_t> pacotesCapturados{0};

    FormatoAudio formato;
    uint32_t pidAlvoUnico = 0;
    bool modoInclusao = false;
    bool usandoFallback = false;

    std::vector<float> saidaTemp;
    std::vector<float> silencio;

    mutable std::mutex travaErro;
    std::string ultimoErro;

    Consumidor consumidor;

    void registrarErro(const std::string& msg) {
        std::lock_guard t(travaErro);
        ultimoErro = msg;
    }

    std::unique_ptr<ClienteSessao> ativarClienteInclude(uint32_t pid, const std::string& nome);
    bool iniciarProcessLoopbackUnico(uint32_t pidAlvo);
    void lacoInclusaoUnica();
    void lacoScanner();
    void lacoMixer();
};

AudioCapture::AudioCapture() : d_(std::make_unique<Interno>()) {}

AudioCapture::~AudioCapture() { parar(); }

std::unique_ptr<ClienteSessao> AudioCapture::Interno::ativarClienteInclude(
    uint32_t pid, const std::string& nome) {
    if (pid == 0 || ehProcessoGreenLabs(pid)) {
        return nullptr;
    }

    AUDIOCLIENT_ACTIVATION_PARAMS parametros{};
    parametros.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    parametros.ProcessLoopbackParams.TargetProcessId = pid;
    parametros.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT propriedade{};
    propriedade.vt = VT_BLOB;
    propriedade.blob.cbSize = sizeof(parametros);
    propriedade.blob.pBlobData = reinterpret_cast<BYTE*>(&parametros);

    auto handler = Microsoft::WRL::Make<HandlerAtivacao>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operacao;

    HRESULT resultado = ::ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &propriedade,
        handler.Get(), &operacao);
    if (FAILED(resultado)) {
        aviso("audio: ActivateAudioInterfaceAsync falhou para {} (pid {}): {}", nome, pid,
              hr(resultado));
        return nullptr;
    }
    if (!handler->esperar(2500, eventoParar)) {
        return nullptr;
    }
    if (FAILED(handler->resultadoFinal) || !handler->cliente) {
        aviso("audio: ativacao INCLUDE falhou para {} (pid {}): {}", nome, pid,
              hr(handler->resultadoFinal));
        return nullptr;
    }

    WAVEFORMATEX wf = criarFormatoPadrao(formato);
    constexpr REFERENCE_TIME kDuracaoBuffer = 200 * 10000;  // 200 ms

    auto sessao = std::make_unique<ClienteSessao>();
    sessao->pid = pid;
    sessao->nome = nome;

    resultado = handler->cliente->Initialize(
        AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, kDuracaoBuffer, 0, &wf, nullptr);
    if (FAILED(resultado)) {
        // Alguns builds exigem EVENTCALLBACK mesmo quando fazemos polling no mixer.
        HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return nullptr;
        resultado = handler->cliente->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            kDuracaoBuffer, 0, &wf, nullptr);
        if (FAILED(resultado)) {
            ::CloseHandle(ev);
            aviso("audio: Initialize INCLUDE falhou para {} (pid {}): {}", nome, pid,
                  hr(resultado));
            return nullptr;
        }
        resultado = handler->cliente->SetEventHandle(ev);
        if (FAILED(resultado)) {
            ::CloseHandle(ev);
            return nullptr;
        }
        sessao->eventoDummy = ev;
    }

    ComPtr<IAudioCaptureClient> cap;
    resultado = handler->cliente->GetService(IID_PPV_ARGS(&cap));
    if (FAILED(resultado)) {
        aviso("audio: GetService INCLUDE falhou para {} (pid {}): {}", nome, pid, hr(resultado));
        return nullptr;
    }

    resultado = handler->cliente->Start();
    if (FAILED(resultado)) {
        aviso("audio: Start INCLUDE falhou para {} (pid {}): {}", nome, pid, hr(resultado));
        return nullptr;
    }

    sessao->cliente = handler->cliente;
    sessao->captura = cap;
    return sessao;
}

bool AudioCapture::Interno::iniciarProcessLoopbackUnico(uint32_t pidAlvo) {
    if (pidAlvo == 0 || ehProcessoGreenLabs(pidAlvo)) {
        registrarErro("processo alvo bloqueado ou invalido");
        return false;
    }

    AUDIOCLIENT_ACTIVATION_PARAMS parametros{};
    parametros.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    parametros.ProcessLoopbackParams.TargetProcessId = pidAlvo;
    parametros.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT propriedade{};
    propriedade.vt = VT_BLOB;
    propriedade.blob.cbSize = sizeof(parametros);
    propriedade.blob.pBlobData = reinterpret_cast<BYTE*>(&parametros);

    auto handler = Microsoft::WRL::Make<HandlerAtivacao>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operacao;

    HRESULT resultado = ::ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &propriedade,
        handler.Get(), &operacao);
    if (FAILED(resultado)) {
        registrarErro("ActivateAudioInterfaceAsync falhou: " + hr(resultado));
        erro("audio: ActivateAudioInterfaceAsync (INCLUDE pid {}) falhou: {}", pidAlvo,
             hr(resultado));
        return false;
    }
    if (!handler->esperar(4000)) {
        registrarErro("ativacao do process loopback expirou");
        erro("audio: ativacao do process loopback (INCLUDE pid {}) expirou em 4s", pidAlvo);
        return false;
    }
    if (FAILED(handler->resultadoFinal) || !handler->cliente) {
        registrarErro("process loopback falhou: " + hr(handler->resultadoFinal));
        erro("audio: process loopback (INCLUDE pid {}) falhou: {}", pidAlvo,
             hr(handler->resultadoFinal));
        return false;
    }

    WAVEFORMATEX wf = criarFormatoPadrao(formato);
    constexpr REFERENCE_TIME kDuracaoBuffer = 200 * 10000;  // 200 ms

    resultado = handler->cliente->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        kDuracaoBuffer, 0, &wf, nullptr);
    if (FAILED(resultado)) {
        registrarErro("IAudioClient::Initialize falhou: " + hr(resultado));
        erro("audio: process loopback Initialize (pid {}) falhou: {}", pidAlvo, hr(resultado));
        return false;
    }

    HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) {
        registrarErro("CreateEventW falhou");
        return false;
    }

    resultado = handler->cliente->SetEventHandle(ev);
    if (FAILED(resultado)) {
        ::CloseHandle(ev);
        registrarErro("SetEventHandle falhou: " + hr(resultado));
        erro("audio: process loopback SetEventHandle (pid {}) falhou: {}", pidAlvo, hr(resultado));
        return false;
    }

    ComPtr<IAudioCaptureClient> cap;
    resultado = handler->cliente->GetService(IID_PPV_ARGS(&cap));
    if (FAILED(resultado)) {
        ::CloseHandle(ev);
        registrarErro("GetService(IAudioCaptureClient) falhou: " + hr(resultado));
        erro("audio: process loopback GetService (pid {}) falhou: {}", pidAlvo, hr(resultado));
        return false;
    }

    clienteUnico = handler->cliente;
    capturaUnica = cap;
    eventoAudio = ev;
    pidAlvoUnico = pidAlvo;
    modoInclusao = true;
    modoMixer = false;
    usandoFallback = false;
    return true;
}

bool AudioCapture::iniciarExcluindo(const std::vector<std::wstring>& appsExcluidos,
                                    Consumidor consumidor) {
    if (d_->rodando.load()) return true;
    if (!consumidor) return false;

    d_->consumidor = std::move(consumidor);
    d_->quadrosComFalha.store(0);
    d_->pacotesCapturados.store(0);
    d_->sessoesAtivasContagem.store(0);
    d_->registrarErro({});

    d_->appsExcluidos = appsExcluidos;
    d_->resumoExcluidosLog.clear();
    for (size_t i = 0; i < appsExcluidos.size(); ++i) {
        if (i > 0) d_->resumoExcluidosLog += ", ";
        d_->resumoExcluidosLog += wParaUtf8(appsExcluidos[i]);
    }
    if (d_->resumoExcluidosLog.empty()) d_->resumoExcluidosLog = "nenhum extra";

    d_->eventoParar = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!d_->eventoParar) {
        d_->registrarErro("CreateEventW falhou");
        erro("audio: nao foi possivel criar evento de parada");
        return false;
    }

    d_->pidAlvoUnico = 0;
    d_->modoInclusao = false;
    d_->modoMixer = true;
    d_->usandoFallback = false;
    d_->rodando.store(true);

    d_->threadScanner = std::thread([this] { d_->lacoScanner(); });
    d_->thread = std::thread([this] { d_->lacoMixer(); });

    info("audio: mixer dinamico multi-sessao INCLUDE iniciado (bloqueados: qualquer GreenLabs + [{}])",
         d_->resumoExcluidosLog);
    return true;
}

bool AudioCapture::iniciarExcluindo(const std::vector<std::string>& appsExcluidos,
                                    Consumidor consumidor) {
    std::vector<std::wstring> listaW;
    listaW.reserve(appsExcluidos.size());
    for (const auto& s : appsExcluidos) {
        if (!s.empty()) listaW.push_back(utf8ParaW(s));
    }
    return iniciarExcluindo(listaW, std::move(consumidor));
}

bool AudioCapture::iniciarIncluindo(uint32_t pidAlvo, Consumidor consumidor) {
    if (d_->rodando.load()) return true;
    if (!consumidor) return false;

    d_->consumidor = std::move(consumidor);
    d_->quadrosComFalha.store(0);
    d_->pacotesCapturados.store(0);
    d_->sessoesAtivasContagem.store(0);
    d_->registrarErro({});

    if (pidAlvo == 0 || ehProcessoGreenLabs(pidAlvo)) {
        d_->registrarErro("Processo GreenLabs nao pode ser capturado no audio");
        aviso("audio: bloqueando iniciarIncluindo para processo GreenLabs ou invalido (pid {})",
              pidAlvo);
        return false;
    }

    if (!d_->iniciarProcessLoopbackUnico(pidAlvo)) {
        d_->clienteUnico.Reset();
        d_->capturaUnica.Reset();
        if (d_->eventoAudio) {
            ::CloseHandle(d_->eventoAudio);
            d_->eventoAudio = nullptr;
        }
        return false;
    }

    d_->eventoParar = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!d_->eventoParar) {
        d_->registrarErro("CreateEventW falhou");
        erro("audio: nao foi possivel criar evento de parada");
        d_->capturaUnica.Reset();
        d_->clienteUnico.Reset();
        if (d_->eventoAudio) {
            ::CloseHandle(d_->eventoAudio);
            d_->eventoAudio = nullptr;
        }
        return false;
    }

    const HRESULT resultado = d_->clienteUnico->Start();
    if (FAILED(resultado)) {
        d_->registrarErro("IAudioClient::Start falhou: " + hr(resultado));
        erro("audio: IAudioClient::Start falhou: {}", hr(resultado));
        d_->capturaUnica.Reset();
        d_->clienteUnico.Reset();
        if (d_->eventoAudio) {
            ::CloseHandle(d_->eventoAudio);
            d_->eventoAudio = nullptr;
        }
        ::CloseHandle(d_->eventoParar);
        d_->eventoParar = nullptr;
        return false;
    }

    d_->sessoesAtivasContagem.store(1);
    d_->rodando.store(true);
    d_->thread = std::thread([this] { d_->lacoInclusaoUnica(); });

    info("audio: capturando via process loopback INCLUDE, apenas arvore do pid {} ({})",
         d_->pidAlvoUnico, nomeDoProcesso(d_->pidAlvoUnico));
    return true;
}

bool AudioCapture::iniciar(uint32_t pidAlvo, Consumidor consumidor, bool incluirApenas) {
    if (incluirApenas) {
        return iniciarIncluindo(pidAlvo, std::move(consumidor));
    }
    return iniciarExcluindo(std::vector<std::wstring>{}, std::move(consumidor));
}

void AudioCapture::parar() {
    if (!d_->rodando.exchange(false)) return;

    if (d_->eventoParar) ::SetEvent(d_->eventoParar);
    if (d_->threadScanner.joinable()) d_->threadScanner.join();
    if (d_->thread.joinable()) d_->thread.join();

    {
        std::lock_guard t(d_->travaMixer);
        d_->sessoes.clear();
    }
    d_->sessoesAtivasContagem.store(0);

    if (d_->clienteUnico) d_->clienteUnico->Stop();
    d_->capturaUnica.Reset();
    d_->clienteUnico.Reset();

    if (d_->eventoAudio) {
        ::CloseHandle(d_->eventoAudio);
        d_->eventoAudio = nullptr;
    }
    if (d_->eventoParar) {
        ::CloseHandle(d_->eventoParar);
        d_->eventoParar = nullptr;
    }
}

bool AudioCapture::ativo() const { return d_->rodando.load(); }
FormatoAudio AudioCapture::formato() const { return d_->formato; }
uint32_t AudioCapture::pidExcluido() const { return d_->pidAlvoUnico; }
bool AudioCapture::modoInclusao() const { return d_->modoInclusao; }
bool AudioCapture::usandoFallback() const { return d_->usandoFallback; }
size_t AudioCapture::sessoesAtivas() const { return d_->sessoesAtivasContagem.load(); }
uint64_t AudioCapture::pacotesCapturados() const { return d_->pacotesCapturados.load(); }
uint64_t AudioCapture::quadrosComFalha() const { return d_->quadrosComFalha.load(); }

std::string AudioCapture::ultimoErro() const {
    std::lock_guard t(d_->travaErro);
    return d_->ultimoErro;
}

void AudioCapture::Interno::lacoInclusaoUnica() {
    const HRESULT comInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD indiceTarefa = 0;
    HANDLE tarefa = ::AvSetMmThreadCharacteristicsW(L"Audio", &indiceTarefa);

    HANDLE esperar[2] = {eventoParar, eventoAudio};

    while (rodando.load()) {
        const DWORD quem = ::WaitForMultipleObjects(2, esperar, FALSE, 200);
        if (quem == WAIT_OBJECT_0) break;  // parar

        UINT32 pacote = 0;
        if (FAILED(capturaUnica->GetNextPacketSize(&pacote))) break;

        while (pacote > 0) {
            BYTE* dados = nullptr;
            UINT32 quadros = 0;
            DWORD sinalizadores = 0;

            HRESULT resultado =
                capturaUnica->GetBuffer(&dados, &quadros, &sinalizadores, nullptr, nullptr);
            if (FAILED(resultado)) break;

            if (sinalizadores & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                quadrosComFalha.fetch_add(quadros, std::memory_order_relaxed);
            }

            if (quadros > 0) {
                const bool mudo = !dados || (sinalizadores & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                if (mudo) {
                    const size_t total = static_cast<size_t>(quadros) * formato.canais;
                    if (silencio.size() < total) silencio.assign(total, 0.0f);
                    consumidor(silencio.data(), quadros);
                } else {
                    consumidor(reinterpret_cast<const float*>(dados), quadros);
                }
                pacotesCapturados.fetch_add(1, std::memory_order_relaxed);
            }

            capturaUnica->ReleaseBuffer(quadros);
            if (FAILED(capturaUnica->GetNextPacketSize(&pacote))) break;
        }
    }

    if (tarefa) ::AvRevertMmThreadCharacteristics(tarefa);
    if (SUCCEEDED(comInit)) ::CoUninitialize();
}

void AudioCapture::Interno::lacoScanner() {
    const HRESULT comInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> falhasRecentes;
    std::string ultimoResumoLog;
    bool primeiroScan = true;

    while (rodando.load()) {
        const auto agora = std::chrono::steady_clock::now();
        const auto desejadas = resolverRaizesAudioPermitidas(appsExcluidos);

        std::unordered_set<uint32_t> desejadasSet;
        desejadasSet.reserve(desejadas.size());
        for (const auto& r : desejadas) desejadasSet.insert(r.pid);

        std::unordered_set<uint32_t> abertas;
        std::vector<uint32_t> pidsParaRemover;
        {
            std::lock_guard t(travaMixer);
            for (const auto& [pid, cli] : sessoes) {
                if (!cli || cli->falhou || !desejadasSet.count(pid)) {
                    pidsParaRemover.push_back(pid);
                } else {
                    abertas.insert(pid);
                }
            }
        }

        // Ativa novas sessoes permitidas FORA da trava para nunca atrasar a thread de audio.
        std::vector<std::unique_ptr<ClienteSessao>> novos;
        for (const auto& r : desejadas) {
            if (!rodando.load()) break;
            if (abertas.count(r.pid)) continue;

            auto itFalha = falhasRecentes.find(r.pid);
            if (itFalha != falhasRecentes.end() &&
                agora - itFalha->second < std::chrono::seconds(5)) {
                continue;
            }

            auto cli = ativarClienteInclude(r.pid, r.nome);
            if (cli) {
                falhasRecentes.erase(r.pid);
                novos.push_back(std::move(cli));
            } else if (rodando.load()) {
                falhasRecentes[r.pid] = agora;
            }
        }

        // Aplica adicoes/remocoes sob a trava e destroi removidos FORA da trava.
        std::vector<std::unique_ptr<ClienteSessao>> removidos;
        std::string resumoAtual;
        size_t totalAtivas = 0;
        {
            std::lock_guard t(travaMixer);
            for (uint32_t pid : pidsParaRemover) {
                auto it = sessoes.find(pid);
                if (it != sessoes.end()) {
                    removidos.push_back(std::move(it->second));
                    sessoes.erase(it);
                }
            }
            for (auto& cli : novos) {
                const uint32_t pid = cli->pid;
                sessoes[pid] = std::move(cli);
            }
            totalAtivas = sessoes.size();
            sessoesAtivasContagem.store(totalAtivas, std::memory_order_relaxed);

            bool primeiro = true;
            for (const auto& [pid, cli] : sessoes) {
                if (!primeiro) resumoAtual += ", ";
                primeiro = false;
                resumoAtual += cli->nome + " (pid " + std::to_string(pid) + ")";
            }
        }

        // Libera clientes removidos fora do mutex.
        removidos.clear();

        if (primeiroScan || resumoAtual != ultimoResumoLog) {
            primeiroScan = false;
            ultimoResumoLog = resumoAtual;
            if (totalAtivas == 0) {
                info("audio: mixer INCLUDE sem apps permitidos no momento (entregando silencio; "
                     "bloqueados: qualquer GreenLabs + [{}])",
                     resumoExcluidosLog);
            } else {
                info("audio: mixer INCLUDE mixando {} app(s): {} | bloqueados: qualquer GreenLabs "
                     "+ [{}]",
                     totalAtivas, resumoAtual, resumoExcluidosLog);
            }
        }

        // Limpa entradas expiradas do mapa de backoff.
        for (auto it = falhasRecentes.begin(); it != falhasRecentes.end();) {
            if (agora - it->second >= std::chrono::seconds(30)) {
                it = falhasRecentes.erase(it);
            } else {
                ++it;
            }
        }

        if (::WaitForSingleObject(eventoParar, 500) == WAIT_OBJECT_0) break;
    }

    if (SUCCEEDED(comInit)) ::CoUninitialize();
}

void AudioCapture::Interno::lacoMixer() {
    const HRESULT comInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD indiceTarefa = 0;
    HANDLE tarefa = ::AvSetMmThreadCharacteristicsW(L"Audio", &indiceTarefa);

    HANDLE timer = ::CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    constexpr uint32_t kQuadrosTick = 480;   // 10 ms @ 48 kHz
    constexpr size_t kAmostrasTick = static_cast<size_t>(kQuadrosTick) * 2;
    constexpr uint32_t kPrimeQuadros = 960;  // 20 ms de amortecimento de jitter
    constexpr uint32_t kMaxQuadros = 2880;   // 60 ms teto maximo de latencia

    saidaTemp.assign(kAmostrasTick, 0.0f);

    auto proximoTick = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);

    while (rodando.load()) {
        const auto agora = std::chrono::steady_clock::now();
        if (proximoTick > agora) {
            const auto restanteNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(proximoTick - agora).count();
            if (timer) {
                LARGE_INTEGER devido{};
                // Unidades de 100 ns negativas = espera relativa.
                devido.QuadPart = -(std::max)(int64_t{1}, restanteNs / 100);
                ::SetWaitableTimer(timer, &devido, 0, nullptr, nullptr, FALSE);
                HANDLE esperar[2] = {eventoParar, timer};
                const DWORD r = ::WaitForMultipleObjects(2, esperar, FALSE, 100);
                if (r == WAIT_OBJECT_0) break;
            } else {
                const DWORD ms = static_cast<DWORD>((std::max)(int64_t{1}, (restanteNs + 999999) / 1000000));
                if (::WaitForSingleObject(eventoParar, ms) == WAIT_OBJECT_0) break;
            }
        } else if (::WaitForSingleObject(eventoParar, 0) == WAIT_OBJECT_0) {
            break;
        }

        proximoTick += std::chrono::milliseconds(10);
        const auto posEspera = std::chrono::steady_clock::now();
        if (posEspera - proximoTick > std::chrono::milliseconds(100)) {
            // Ressincroniza apos suspensao do sistema sem rajadas atrasadas.
            proximoTick = posEspera + std::chrono::milliseconds(10);
        }

        std::fill(saidaTemp.begin(), saidaTemp.end(), 0.0f);
        bool temAudioNaoZero = false;

        {
            std::lock_guard t(travaMixer);
            for (auto& [pid, cli] : sessoes) {
                (void)pid;
                if (!cli || cli->falhou || !cli->captura) continue;

                bool recebeuPacote = false;
                UINT32 pacote = 0;
                if (FAILED(cli->captura->GetNextPacketSize(&pacote))) {
                    cli->falhou = true;
                    continue;
                }

                while (pacote > 0) {
                    BYTE* dados = nullptr;
                    UINT32 quadros = 0;
                    DWORD flags = 0;
                    HRESULT r = cli->captura->GetBuffer(&dados, &quadros, &flags, nullptr, nullptr);
                    if (FAILED(r)) {
                        cli->falhou = true;
                        break;
                    }
                    if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                        quadrosComFalha.fetch_add(quadros, std::memory_order_relaxed);
                    }
                    const bool mudo = !dados || (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                    if (quadros > 0) {
                        recebeuPacote = true;
                        cli->empurrar(reinterpret_cast<const float*>(dados), quadros, mudo);
                    }
                    cli->captura->ReleaseBuffer(quadros);
                    if (FAILED(cli->captura->GetNextPacketSize(&pacote))) {
                        cli->falhou = true;
                        break;
                    }
                }

                if (cli->quadrosNoAnel > kMaxQuadros) {
                    cli->descartarMaisAntigosAte(kPrimeQuadros);
                }

                if (recebeuPacote) {
                    cli->ticksSemPacote = 0;
                } else {
                    ++cli->ticksSemPacote;
                }

                if (!cli->preparado) {
                    if (cli->quadrosNoAnel >= kPrimeQuadros) {
                        cli->preparado = true;
                    } else if (cli->quadrosNoAnel > 0 && cli->ticksSemPacote >= 2) {
                        cli->somarEAdiantar(saidaTemp.data(), kQuadrosTick);
                        temAudioNaoZero = true;
                    }
                }

                if (cli->preparado) {
                    if (cli->quadrosNoAnel >= kQuadrosTick) {
                        cli->somarEAdiantar(saidaTemp.data(), kQuadrosTick);
                        temAudioNaoZero = true;
                    } else if (cli->quadrosNoAnel > 0) {
                        cli->somarEAdiantar(saidaTemp.data(), cli->quadrosNoAnel);
                        cli->preparado = false;
                        temAudioNaoZero = true;
                    } else {
                        cli->preparado = false;
                    }
                }
            }
        }

        if (temAudioNaoZero) {
            for (float& amostra : saidaTemp) {
                amostra = limitarAmostra(amostra);
            }
        }

        consumidor(saidaTemp.data(), kQuadrosTick);
        pacotesCapturados.fetch_add(1, std::memory_order_relaxed);
    }

    if (timer) ::CloseHandle(timer);
    if (tarefa) ::AvRevertMmThreadCharacteristics(tarefa);
    if (SUCCEEDED(comInit)) ::CoUninitialize();
}

}  // namespace gl
