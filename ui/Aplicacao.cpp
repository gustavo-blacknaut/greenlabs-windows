#include "ui/Aplicacao.h"

#include "ui/Bandeja.h"

#include <windows.h>

#include <windowsx.h>  // GET_X_LPARAM e GET_Y_LPARAM

#include <d3d11.h>
#include <objbase.h>
#include <wrl/client.h>

#include <atomic>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "audio/AudioCodec.h"
#include "audio/AudioPlayer.h"
#include "audio/FilaAudio.h"
#include "capture/AudioCapture.h"
#include "capture/CameraCapture.h"
#include "capture/Cursor.h"
#include "config/Config.h"
#include "capture/ProcessTree.h"
#include "capture/ScreenCapture.h"
#include "capture/WindowCapture.h"
#include "decoder/VideoDecoder.h"
#include "encoder/VideoEncoder.h"
#include "network/Hospedeiro.h"
#include "network/Midia.h"
#include "network/Signaling.h"
#include "ui/Icones.h"
#include "ui/Renderizador.h"
#include "ui/Tema.h"
#include "util/Log.h"
#include "video/ColorConverter.h"

// O define vem do CMake como texto comum; a interface desenha em wide.
#define GL_W2(x) L##x
#define GL_W(x) GL_W2(x)
#define GREENLABS_VERSAO_W GL_W(GREENLABS_VERSAO)

using Microsoft::WRL::ComPtr;

namespace gl {
namespace {

// O identificador que o servidor usa quando esta retransmitindo o video.
// Ele participa da sala, mas nao e uma pessoa.
constexpr const char* kIdDoSFU = "sfu";

// A thread do WASAPI é de tempo real: ela não pode alocar, travar nem esperar
// por ninguém. Cada uma dessas coisas estava acontecendo, e o efeito não ficava
// contido no áudio - a captura atrasava, o transporte engasgava, e o ping
// chegou a 679 ms com o servidor no mesmo país.
//
// Daí o anel abaixo, de tamanho fixo e sem trava: a captura escreve num espaço
// que já existe e segue adiante. Quem envia é outra thread.


const wchar_t* kClasse = L"GreenLabsJanela";

std::wstring paraW(const std::string& texto) {
    if (texto.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, texto.c_str(), -1, nullptr, 0);
    std::wstring saida(n > 1 ? static_cast<size_t>(n - 1) : 0, L'\0');
    if (n > 1) ::MultiByteToWideChar(CP_UTF8, 0, texto.c_str(), -1, saida.data(), n);
    return saida;
}

std::string paraUtf8(const std::wstring& texto) {
    if (texto.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, texto.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string saida(n > 1 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) {
        ::WideCharToMultiByte(CP_UTF8, 0, texto.c_str(), -1, saida.data(), n, nullptr, nullptr);
    }
    return saida;
}

bool dentro(const D2D1_RECT_F& area, float x, float y) {
    return x >= area.left && x <= area.right && y >= area.top && y <= area.bottom;
}

enum class Tela { Entrada, AoVivo };

// Taxa e resolução são fixas de propósito. Deixar o encoder seguir a taxa de
// entrega da duplicação - que varia com o quanto a tela muda - faz o bitrate
// oscilar e o outro lado ver a imagem acelerar e travar. Fixando, cada quadro
// tem o mesmo peso e o controle de bitrate tem um alvo estável.
struct Qualidade {
    const wchar_t* rotulo;
    uint32_t largura;
    uint32_t altura;
    uint32_t fps;
    uint32_t bitrate;
};

constexpr Qualidade kQualidades[] = {
    {L"480p 24fps",   854,  480, 24, 1'200'000},
    {L"480p 30fps",   854,  480, 30, 1'500'000},
    {L"720p 30fps",  1280,  720, 30, 3'000'000},
    {L"720p 60fps",  1280,  720, 60, 5'000'000},
    {L"1080p 30fps", 1920, 1080, 30, 5'500'000},
    {L"1080p 60fps", 1920, 1080, 60, 8'500'000},
};

std::wstring nomeAmigavelApp(const std::string& proc) {
    if (proc == "msedge") return L"Microsoft Edge";
    if (proc == "chrome") return L"Google Chrome";
    if (proc == "firefox") return L"Firefox";
    if (proc == "opera" || proc == "opera_gx") return L"Opera";
    if (proc == "brave") return L"Brave";
    if (proc == "spotify") return L"Spotify";
    if (proc == "discord" || proc == "discordptb" || proc == "discordcanary" ||
        proc == "discorddevelopment") return L"Discord";
    if (proc == "vlc") return L"VLC";
    if (proc == "obs64" || proc == "obs32") return L"OBS Studio";
    if (proc == "steam" || proc == "steamwebhelper") return L"Steam";
    if (proc == "code") return L"VS Code";
    if (proc == "teams" || proc == "ms-teams") return L"Teams";
    if (proc == "whatsapp") return L"WhatsApp";
    if (proc == "telegram") return L"Telegram";
    std::wstring w = paraW(proc);
    if (!w.empty()) w[0] = static_cast<wchar_t>(::towupper(w[0]));
    return w;
}

// Extrai o identificador comum do dono da faixa ("greenlabs-XXXXXXXX") para
// parear vídeo e áudio do mesmo participante no controle de mute por stream.
std::string chaveDonoDaFaixa(const std::string& faixaId) {
    if (faixaId.rfind("greenlabs-", 0) == 0 && faixaId.size() >= 18) {
        return faixaId.substr(0, 18);
    }
    const size_t hash = faixaId.find('#');
    return hash == std::string::npos ? faixaId : faixaId.substr(0, hash);
}

// Campo de texto: guarda o conteúdo e se está com o foco. O desenho fica na
// Aplicacao, que é quem conhece o layout.
struct Campo {
    std::wstring valor;
    std::wstring dica;
    D2D1_RECT_F area{};
    bool focado = false;
    bool senha = false;

    // Ctrl+A não tem seleção parcial aqui: ou tudo está marcado, ou nada. É o
    // que a combinação faz na prática num campo de uma linha - marca tudo para
    // a próxima tecla substituir.
    bool tudoSelecionado = false;
};

}  // namespace

struct Aplicacao::Interno {
    // Texto mostrado quando iniciar() nao chega ao fim.
    std::wstring motivoFalha;

    HWND janela = nullptr;

    // O icone ao lado do relogio. Fechar a janela esconde para ca.
    Bandeja bandeja;
    bool avisouDaBandeja = false;   // o balao aparece uma vez so
    bool saindoDeVerdade = false;   // "Sair" do menu: agora WM_CLOSE fecha mesmo
    Renderizador render;

    ScreenCapture tela;
    Cursor cursor;
    bool cursorPronto = false;
    ColorConverter conversor;
    VideoEncoder encoder;

    // Recepção. O decodificador entrega NV12, que o Direct2D não sabe desenhar,
    // então o mesmo Video Processor faz a volta para BGRA.
    // Uma transmissão que está chegando. Uma por pessoa que transmite.
    //
    // Cada uma tem decodificador próprio porque um decodificador H.264 guarda
    // estado entre quadros - a cadeia de referências. Alimentar o mesmo com
    // dois fluxos diferentes produz lixo, e era por isso que só dava para ver
    // uma pessoa por vez.
    struct Transmissao {
        std::string id;
        // Quem transmite. Vem do identificador da faixa; vazio enquanto o dono
        // ainda nao apareceu na lista de participantes.
        std::string dono;
        std::string nome;
        VideoDecoder decodificador;
        bool decodificadorPronto = false;

        // Rodízio de três, pelo mesmo motivo de sempre: aquele em que o Video
        // Processor escreve nunca é o que a interface está desenhando.
        static constexpr int kBuffers = 3;
        ColorConverter exibicao[kBuffers];
        bool exibicaoPronta[kBuffers] = {false, false, false};
        int exibicaoAtual = 0;

        std::mutex travaQuadro;
        ID3D11Texture2D* quadro = nullptr;
        uint32_t largura = 0;
        uint32_t altura = 0;

        std::mutex travaFila;
        std::deque<std::vector<uint8_t>> fila;

        // Última vez que chegou pacote. Serve para tirar da lista quem parou de
        // transmitir: o servidor não avisa fim de faixa, o fluxo só seca.
        std::chrono::steady_clock::time_point visto{};
    };

    std::mutex travaTransmissoes;
    std::map<std::string, std::unique_ptr<Transmissao>> transmissoes;

    // Qual está no palco. Vazio significa "a primeira que houver".
    std::string noPalco;

    VideoDecoder decodificador;

    // Três conversores em rodízio, e não um.
    //
    // O conversor reaproveita a mesma textura de saída a cada quadro. Com um
    // só, a thread do decodificador escrevia nela com o Video Processor
    // enquanto a thread da interface desenhava a partir dela - o Direct2D
    // então precisa esperar o Blt terminar, e essa espera é uma parada de GPU
    // dentro do laço da interface. Era boa parte do "a tela trava quando os
    // dois rodam juntos": sozinho não havia com quem esperar.
    //
    // Em rodízio, aquele em que o decodificador escreve nunca é o que a
    // interface está lendo. São 8 MB por textura em 1080p; três é barato.

    // Medição do caminho de recepção. Sem isto, "está travando" não diz onde.
    std::atomic<uint64_t> videoChegou{0};
    std::atomic<uint64_t> videoDescartes{0};
    std::atomic<uint64_t> videoPicoFila{0};
    std::atomic<uint64_t> videoDecodado{0};
    std::atomic<uint64_t> videoDecodeUsPico{0};
    std::atomic<uint64_t> videoDecodeUsSoma{0};
    std::chrono::steady_clock::time_point marcaVideo = std::chrono::steady_clock::now();
    AudioCapture audio;
    AudioEncoder audioEnc;
    std::mutex travaAudioDec;
    std::map<std::string, std::unique_ptr<AudioDecoder>> audioDecodificadores;
    std::unordered_set<std::string> streamsMutadas;
    std::map<std::string, int> volumesStreams;
    std::vector<float> pcmEscalado;
    std::unordered_set<std::string> streamsOcultas;
    AudioPlayer alto;
    std::chrono::steady_clock::time_point ultimaTentativaAlto{};
    std::wstring erroAudio;

    bool streamMutada(const std::string& faixaId) {
        std::lock_guard t(travaAudioDec);
        return streamsMutadas.count(chaveDonoDaFaixa(faixaId)) > 0;
    }
    void alternarMuteStream(const std::string& faixaId) {
        const std::string chave = chaveDonoDaFaixa(faixaId);
        std::lock_guard t(travaAudioDec);
        if (!streamsMutadas.erase(chave)) streamsMutadas.insert(chave);
    }
    int volumeStream(const std::string& faixaId) {
        const std::string chave = chaveDonoDaFaixa(faixaId);
        std::lock_guard t(travaAudioDec);
        auto it = volumesStreams.find(chave);
        return it == volumesStreams.end() ? 100 : it->second;
    }
    void definirVolumeStream(const std::string& faixaId, int pct) {
        const int clamped = (std::max)(0, (std::min)(100, pct));
        const std::string chave = chaveDonoDaFaixa(faixaId);
        std::lock_guard t(travaAudioDec);
        volumesStreams[chave] = clamped;
    }
    bool streamOculta(const std::string& faixaId) const {
        return streamsOcultas.count(faixaId) > 0;
    }
    void alternarOcultarStream(const std::string& faixaId) {
        if (!streamsOcultas.erase(faixaId)) {
            streamsOcultas.insert(faixaId);
            std::lock_guard t(travaTransmissoes);
            if (noPalco == faixaId) noPalco.clear();
        }
    }

    // Reaproveitada a cada pacote de audio: alocar numa thread de tempo real e
    // o tipo de coisa que sai como estalo.
    std::vector<std::shared_ptr<ConexaoPar>> destinosAudio;

    // O envio de audio NAO acontece na thread do WASAPI. Ela e de tempo real:
    // o send faz criptografia e escrita no socket, e fazer isso ali trava a
    // captura (que sai como estalo) e ocupa o transporte (que atrasa o video).
    // A thread de captura so enfileira; quem envia e esta aqui.
    // Fila limitada; nunca sobrescreve um pacote que a rede esteja lendo.
    FilaAudio filaAudio;

    std::atomic<int64_t> picoAudioUs{0};
    std::atomic<int64_t> somaAudioUs{0};
    std::atomic<uint64_t> chamadasAudio{0};
    std::chrono::steady_clock::time_point marcaAudio = std::chrono::steady_clock::now();
    std::thread threadAudio;
    std::atomic<bool> enviandoAudio{false};
    void lacoEnvioAudio();

    // O mesmo para o video que CHEGA. Decodificar dentro do callback da rede
    // segura a thread que tambem responde ping e trata RTP - com decodificador
    // de software a 1080p sao dezenas de milissegundos por quadro, e o ping
    // aparecia em 679 ms com o servidor no mesmo pais.
    std::mutex travaFilaVideo;
    std::condition_variable temVideo;
    bool videoPendente = false;
    bool aceitarVideo = true;
    std::thread threadVideo;
    std::atomic<bool> decodificando{false};

    /// Encerra a thread de decodificacao e espera por ela.
    ///
    /// Precisa ser chamada em TODO caminho de saida: uma std::thread destruida
    /// ainda ativa chama std::terminate, e o processo morre com
    /// STATUS_STACK_BUFFER_OVERRUN - um crash na saida, sem nada no log.
    void pararDecodificacao() {
        {
            std::lock_guard t(travaFilaVideo);
            aceitarVideo = false;
            decodificando.store(false);
            videoPendente = false;
        }
        temVideo.notify_all();
        if (threadVideo.joinable()) threadVideo.join();
    }

    /// Solta a câmera antes de o dispositivo D3D morrer.
    ///
    /// As texturas dela pertencem ao dispositivo da captura, e trocar de
    /// monitor cria um novo. Deixar a câmera viva por cima disso é ficar com
    /// ponteiro para memória de uma GPU que já não é a nossa.
    void soltarCamerasDoDispositivo() {
        for (auto& c : camerasAbertas) {
            c->captura.parar();
            render.esquecerVideo("cam:" + c->id);
        }
        camerasAbertas.clear();
    }

    /// Reabre a câmera escolhida no dispositivo atual, se houver uma.
    void reabrirCameras() {
        const auto escolhidas = camerasEscolhidas;
        soltarCamerasDoDispositivo();
        aplicarCameras(escolhidas);
    }
    void lacoDecodificacao();
    std::vector<std::shared_ptr<ConexaoPar>> destinosVideo;
    Signaling sinal;

    Tela telaAtual = Tela::Entrada;
    bool atualizarEntrada = true;

    Campo campoNome{L"", L"como os outros vão te ver"};
    Campo campoServidor{L"", L"exemplo.com:25640"};
    Campo campoSala{L"call1", L"call1"};
    Campo campoSenha{L"", L"opcional", {}, false, true};
    Campo campoNovoApp{L"", L"ex: teamspeak, obs64, spotify"};
    Campo campoNovoServidor{L"", L"exemplo.com:25640"};
    Campo campoNovaSala{L"call1", L"call1"};
    Campo campoNovoApelido{L"", L"apelido opcional"};
    Campo campoPortaHospedar{L"25640", L"25640"};

    Hospedeiro hospedeiro;
    bool hospedarTunel = true;
    D2D1_RECT_F btHospedarTunel{}, btHospedarIniciar{}, btHospedarBaixarTunel{};
    D2D1_RECT_F btCopiarLinkPub{}, btUsarLinkPub{};
    D2D1_RECT_F btCopiarIpLocal{}, btUsarIpLocal{};
    D2D1_RECT_F btCopiarIpVpn{}, btUsarIpVpn{};
    void copiarTexto(const std::wstring& texto, const std::wstring& msgToast);

    Config config;
    std::vector<D2D1_RECT_F> btServidores;

    std::vector<MonitorInfo> monitores;

    // O monitor que a captura principal abre. É dele que sai o dispositivo
    // D3D11 usado por todo o resto - encoder, decodificador e interface.
    int monitorEscolhido = 0;

    // Telas EXTRAS, que entram lado a lado com a principal.
    //
    // Cada uma abre a duplicação no MESMO dispositivo da principal: o Video
    // Processor compõe as duas numa passada, e ele não atravessa dispositivos.
    // Por isso elas usam iniciarCom, e por isso um monitor ligado em outra
    // placa não pode entrar - o que acontece em notebook híbrido.
    std::vector<std::unique_ptr<ScreenCapture>> telasExtras;
    // As telas que vão na transmissão, por índice de monitor.
    //
    // Pode ser vazia: nesse caso vão só as câmeras, e "só a câmera" deixa de
    // ser um modo com botão próprio para ser o que ele sempre foi - nenhuma
    // tela marcada. Um modo a menos para explicar, e um a menos para manter.
    std::vector<int> telasLigadas;

    // As câmeras que vão na transmissão, pelo caminho do dispositivo.
    std::vector<std::string> camerasEscolhidas;

    // Captura de janelas individuais (sem borda amarela).
    std::vector<WindowInfo> janelasDisponiveis;
    std::vector<HWND> janelasLigadas;
    std::vector<std::unique_ptr<WindowCapture>> janelasCapturadas;
    std::vector<ID3D11Texture2D*> quadrosJanelas;
    std::vector<ID3D11Texture2D*> entradasVideo;

    bool janelaLigada(HWND h) const {
        return std::find(janelasLigadas.begin(), janelasLigadas.end(), h) != janelasLigadas.end();
    }
    void abrirJanelasCapturadas() {
        fecharJanelasCapturadas();
        for (HWND h : janelasLigadas) {
            if (!::IsWindow(h)) continue;
            auto cap = std::make_unique<WindowCapture>();
            if (cap->iniciar(h, tela.dispositivo(), tela.contexto())) {
                janelasCapturadas.push_back(std::move(cap));
            }
        }
        quadrosJanelas.resize(janelasCapturadas.size(), nullptr);
    }
    void fecharJanelasCapturadas() {
        for (auto& j : janelasCapturadas) j->parar();
        janelasCapturadas.clear();
        quadrosJanelas.clear();
    }

    bool telaLigada(int indice) const {
        return std::find(telasLigadas.begin(), telasLigadas.end(), indice) != telasLigadas.end();
    }
    bool cameraLigada(const std::string& id) const {
        return std::find(camerasEscolhidas.begin(), camerasEscolhidas.end(), id) !=
               camerasEscolhidas.end();
    }

    /// Abre a duplicação das telas ligadas que não são a principal.
    ///
    /// A principal já é capturada pelo `tela`, que é também de onde sai o
    /// dispositivo D3D de todo o resto. As outras entram por iniciarCom, no
    /// mesmo dispositivo: o Video Processor compõe numa passada, e ele não
    /// atravessa dispositivos.
    void abrirTelasExtras() {
        fecharTelasExtras();
        for (int indice : telasLigadas) {
            if (indice == monitorEscolhido) continue;
            auto captura = std::make_unique<ScreenCapture>();
            if (captura->iniciarCom(tela.dispositivo(), tela.contexto(),
                                    static_cast<uint32_t>(indice))) {
                telasExtras.push_back(std::move(captura));
            }
        }
    }

    void fecharTelasExtras() {
        for (auto& extra : telasExtras) extra->parar();
        telasExtras.clear();
        for (auto& copia : copiasExtras) copia.Reset();
        copiasExtras.clear();
    }

    // Cópia própria de cada tela extra.
    //
    // A textura que a duplicação entrega vale só até a próxima leitura, e a
    // duplicação só entrega quando aquela tela muda. Sem a cópia, um monitor
    // parado deixaria de existir no quadro seguinte - piscando entre a imagem e
    // preto conforme a outra tela se mexesse.
    std::vector<ComPtr<ID3D11Texture2D>> copiasExtras;

    bool montarEncoder(uint32_t largura, uint32_t altura, const Qualidade& q);
    void trocarPrincipal(int novo);
    int qualidadeEscolhida = 4;  // 1080p 30fps

    // Mandar o som do sistema junto com a tela. Só vale para o que sai daqui:
    // o que chega dos outros toca sempre.
    bool audioLigado = true;

    // Câmera.
    //
    // Ela NÃO vai numa segunda faixa de vídeo: o servidor abre um transceiver
    // de vídeo por pessoa, e o id da faixa de saída é montado a partir do dono
    // mais o tipo - duas faixas de vídeo do mesmo dono colidiriam e a segunda
    // seria descartada em silêncio. A câmera entra COMPOSTA no mesmo quadro,
    // pelo Video Processor, e por isso quem assiste pelo Electron ou pelo
    // celular a vê sem que nada mude do lado deles.
    // Uma câmera aberta.
    //
    // São várias porque a pessoa pode ligar todas as que tem - a webcam da
    // mesa e a do celular por Iriun, por exemplo, e as duas entram no quadro.
    // Cada uma traz o próprio conversor para a tela: a câmera entrega NV12 e o
    // desenho quer BGRA, e o tamanho de uma não serve para a outra.
    struct CameraAberta {
        std::string id;
        std::string nome;
        CameraCapture captura;

        ColorConverter paraTela;
        bool paraTelaPronta = false;
        uint32_t paraTelaL = 0;
        uint32_t paraTelaA = 0;

        /// O quadro mais recente já em BGRA, pronto para desenhar. Nulo
        /// enquanto a câmera não entregar nada.
        ID3D11Texture2D* previa(ID3D11Device* dispositivo, ID3D11DeviceContext* contexto) {
            ID3D11Texture2D* nv12 = captura.quadro();
            if (!nv12) return nullptr;
            const uint32_t l = captura.largura();
            const uint32_t a = captura.altura();
            if (l == 0 || a == 0) return nullptr;
            if (!paraTelaPronta || paraTelaL != l || paraTelaA != a) {
                paraTelaPronta =
                    paraTela.iniciar(dispositivo, contexto, l, a, l, a, ColorConverter::Saida::Bgra);
                paraTelaL = l;
                paraTelaA = a;
                if (!paraTelaPronta) return nullptr;
            }
            return paraTela.converter(nv12);
        }
    };

    // As que estão abertas agora, na ordem em que foram escolhidas.
    std::vector<std::unique_ptr<CameraAberta>> camerasAbertas;

    // O que o computador tem, lido no arranque. Enumerar não acende luzinha.
    std::vector<CameraInfo> cameras;

    /// Acha uma câmera aberta pelo caminho do dispositivo.
    CameraAberta* cameraAberta(const std::string& id) {
        for (auto& c : camerasAbertas) {
            if (c->id == id) return c.get();
        }
        return nullptr;
    }

    /// Quantas estão abertas e entregando imagem.
    size_t camerasVivas() const {
        size_t total = 0;
        for (const auto& c : camerasAbertas) {
            if (c->captura.ativa()) ++total;
        }
        return total;
    }

    /// Abre e fecha câmeras até a lista de abertas bater com a escolhida.
    ///
    /// Chamada depois de qualquer mudança na escolha. Não derruba a conexão:
    /// só o encoder e o conversor são refeitos, pelo mesmo caminho da troca de
    /// qualidade - derrubar a chamada inteira para acender uma webcam faria
    /// todo mundo na sala perder a imagem por dois segundos.
    void aplicarCameras(const std::vector<std::string>& escolhidas);

    // Prévia da câmera na interface.

    // Volume do que chega da chamada, de 0 a 100.
    int volumeDaChamada = 100;
    D2D1_RECT_F barraVolume{};
    bool arrastandoVolume = false;

    /// Converte a posicao do mouse na barra em volume, e aplica na hora.
    void ajustarVolumePor(float x) {
        const float largura = barraVolume.right - barraVolume.left;
        if (largura <= 0) return;
        const float fracao = (x - barraVolume.left) / largura;
        const int novo = static_cast<int>((fracao < 0 ? 0 : (fracao > 1 ? 1 : fracao)) * 100.0f + 0.5f);
        if (novo == volumeDaChamada) return;
        volumeDaChamada = novo;
        alto.definirVolume(static_cast<float>(novo) / 100.0f);
    }
    bool transmitindo = false;
    std::wstring aviso;

    // Onde o ponteiro está.
    //
    // O desenho aqui é imediato: nada guarda estado de "este botão está sob o
    // cursor". Guardar a posição do último movimento é o que permite a um botão
    // se acender ao ser apontado - e sem isso a interface inteira parecia
    // morta, porque nada respondia antes do clique.
    float mouseX = -1;
    float mouseY = -1;

    // Recalculado a cada desenho, para o ponteiro virar mãozinha em cima do que
    // é clicável. Sem isto não havia como saber o que era botão e o que era
    // enfeite.
    bool sobreClicavel = false;

    bool sobre(const D2D1_RECT_F& area) const {
        return mouseX >= area.left && mouseX <= area.right && mouseY >= area.top &&
               mouseY <= area.bottom;
    }

    /// Marca a área como clicável para o quadro atual e diz se o ponteiro está
    /// nela. Usar isto em vez de sobre() é o que mantém o cursor certo.
    bool apontando(const D2D1_RECT_F& area) {
        if (!sobre(area)) return false;
        sobreClicavel = true;
        return true;
    }

    // Rolagem do painel lateral.
    //
    // O painel empilhava monitores, qualidades, câmeras, som, volume, a sala
    // inteira e um cartão por transmissão numa coluna de altura fixa. Com
    // quatro pessoas na sala o fim da lista passava por baixo dos botões, e
    // clicar num nome acertava o SAIR. Agora a lista rola e o que sai da área
    // é recortado.
    float rolagem = 0;
    float alturaConteudo = 0;
    float alturaVisivel = 0;
    D2D1_RECT_F areaRolavel{};

    void rolar(float passos) {
        const float limite = alturaConteudo - alturaVisivel;
        if (limite <= 0) { rolagem = 0; return; }
        rolagem -= passos * 48.0f;
        if (rolagem < 0) rolagem = 0;
        if (rolagem > limite) rolagem = limite;
    }

    // Tamanho para o qual o conversor, o encoder e o cursor foram montados.
    // Zero significa "ainda não montei nada", e aí a primeira captura não conta
    // como mudança.
    uint32_t larguraMontada = 0;
    uint32_t alturaMontada = 0;
    bool precisaRemontar = false;

    /// Refaz o caminho de vídeo depois de o monitor mudar de resolução.
    ///
    /// Roda no laço principal, fora da trava da captura: pararEncodeSomente
    /// pega essa mesma trava, e chamar daqui de dentro travaria o programa.
    void remontarVideo() {
        precisaRemontar = false;
        // As medidas guardadas na lista são as antigas, e é delas que sai o
        // tamanho de saída do encoder.
        monitores = ScreenCapture::listarMonitores();
        reiniciarEncode();
    }

    // ---- modal "Escolha o que transmitir"
    //
    // É a mesma janela do cliente em Electron: um cartão no meio da tela, com
    // abas para telas e câmeras, miniaturas ao vivo e o interruptor do som no
    // pé. Escolher o que vai no ar deixou de ser uma lista solta na lateral e
    // virou um momento - que é o que a pessoa espera ao clicar em TRANSMITIR.
    //
    // A escolha fica AQUI enquanto o modal está aberto, e só vale ao confirmar.
    // Aplicar a cada clique acenderia e apagaria webcam a cada indecisão.
    enum class Modal { Nenhum, Fonte, Config };
    Modal modal = Modal::Nenhum;
    bool modalAberto() const { return modal != Modal::Nenhum; }

    int abaModal = 0;  // 0 telas, 1 janelas, 2 câmeras (se houver)
    std::vector<int> telasNoModal;
    std::vector<HWND> janelasNoModal;
    std::vector<std::string> camerasNoModal;
    int modoAudioNoModal = 0;  // 0 tudo menos Discord, 1 só um programa, 2 sem som
    std::string appAudioNoModal;
    int qualidadeNoModal = 4;

    D2D1_RECT_F btModalFechar{}, btModalConfirmar{};
    D2D1_RECT_F btModalModoAudio[3]{};
    std::vector<D2D1_RECT_F> btModalAppsAudio;
    D2D1_RECT_F btAbaTelas{}, btAbaJanelas{}, btAbaCameras{};
    std::vector<D2D1_RECT_F> btCartoesModal;
    std::vector<std::unique_ptr<WindowCapture>> previasJanelasModal;
    std::chrono::steady_clock::time_point ultimaPreviaJanela{};

    // Modal de configuracao.
    int abaConfig = 0;  // 0 conexao, 1 audio, 2 servidores, 3 diagnostico
    std::wstring avisoConfig;
    float rolagemConfig = 0;
    float alturaConteudoConfig = 0;
    D2D1_RECT_F areaRolavelConfig{};
    std::vector<D2D1_RECT_F> btAbasConfig;
    std::vector<D2D1_RECT_F> btServidoresConfig;
    std::vector<D2D1_RECT_F> btFavoritarServidor;
    std::vector<D2D1_RECT_F> btRemoverServidor;
    D2D1_RECT_F btAdicionarServidor{};
    std::vector<D2D1_RECT_F> btRemoverAppExcluido;
    std::vector<std::string> appsRodando;
    std::vector<D2D1_RECT_F> btAppsRodando;
    D2D1_RECT_F btModoBlacklist{}, btModoWhitelist{}, btModoSemSom{};
    D2D1_RECT_F btAdicionarApp{}, btRestaurarApps{}, btAtualizarApps{};
    D2D1_RECT_F btConfigConcluir{}, btSalvarPadrao{}, btRestaurar{}, btEngrenagem{};
    D2D1_RECT_F btLimparLog{};
    D2D1_RECT_F btRecolherPainel{};
    bool painelRecolhido = false;

    // Toast discreto (ex: "Link copiado!").
    std::wstring toastTexto;
    std::chrono::steady_clock::time_point toastExpira{};
    void mostrarToast(const std::wstring& texto) {
        toastTexto = texto;
        toastExpira = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    }
    void desenharToast();
    void copiarLinkConvite();

    // Tooltip do botão atualmente sob o ponteiro.
    std::wstring dicaAtual;
    D2D1_RECT_F areaDica{};
    void registrarDica(const D2D1_RECT_F& area, const std::wstring& texto) {
        if (sobre(area)) {
            dicaAtual = texto;
            areaDica = area;
        }
    }
    void desenharDica();

    // Barra de acoes: em quantos quadros o palco se divide, e os botoes dela.
    //
    // 1, 2 ou 4, como no Electron. Com mais quadros do que transmissoes, os que
    // sobram ficam vazios de proposito: sem eles, a unica transmissao pularia de
    // tamanho a cada pessoa que entra.
    int divisoes = 1;
    D2D1_RECT_F btBarraFonte{}, btBarraCamera{}, btBarraAudio{}, btBarraLink{}, btBarraSair{}, btBarraTransmitir{};
    std::vector<D2D1_RECT_F> btDivisoes;
    void desenharBarraDeAcoes();
    void iniciarAudioSomente();
    void pararAudioSomente();
    void alternarAudioAoVivo();

    // Zoom & Pan por quadro do palco.
    struct EstadoZoom {
        float zoom = 1.0f;
        float panX = 0.0f;
        float panY = 0.0f;
    };
    std::map<std::string, EstadoZoom> zoomsQuadros;
    bool arrastandoPan = false;
    std::string chavePan;
    float panInicioMouseX = 0.0f;
    float panInicioMouseY = 0.0f;
    float panInicioX = 0.0f;
    float panInicioY = 0.0f;
    D2D1_RECT_F areaPanAtiva{};

    // Os quadros do palco e o que ha em cada um, para o clique saber onde caiu.
    std::vector<D2D1_RECT_F> btQuadros;
    std::vector<std::string> chavesQuadros;
    D2D1_RECT_F btExpandirQuadro{};
    std::vector<D2D1_RECT_F> btMutarQuadros;
    std::vector<std::string> chavesMutarQuadros;
    std::vector<D2D1_RECT_F> btOcultarQuadros;
    std::vector<std::string> chavesOcultarQuadros;
    std::vector<D2D1_RECT_F> btResetZoomQuadros;
    std::vector<std::string> chavesResetZoomQuadros;
    std::vector<D2D1_RECT_F> btMutarSidebar;
    std::vector<std::string> chavesMutarSidebar;
    std::vector<D2D1_RECT_F> btOcultarSidebar;
    std::vector<std::string> chavesOcultarSidebar;
    std::vector<D2D1_RECT_F> btVolumesSidebar;
    std::vector<std::string> chavesVolumesSidebar;
    bool arrastandoVolumeStream = false;
    std::string chaveVolumeStream;
    D2D1_RECT_F barraVolumeStreamAtiva{};

    void ajustarVolumeStreamPor(float x) {
        const float largura = barraVolumeStreamAtiva.right - barraVolumeStreamAtiva.left;
        if (largura <= 0 || chaveVolumeStream.empty()) return;
        const float fracao = (x - barraVolumeStreamAtiva.left) / largura;
        const int novo = static_cast<int>((fracao < 0 ? 0 : (fracao > 1 ? 1 : fracao)) * 100.0f + 0.5f);
        definirVolumeStream(chaveVolumeStream, novo);
    }

    // Campo desenhado sem o rotulo por cima - dentro do modal o rotulo ja vem
    // separado, e o desenharCampo original o desenha acima da area.
    void desenharCampoSimples(Campo& campo);

    // Rolagem da grade do modal, medida como a do painel lateral.
    float rolagemModal = 0;
    float alturaConteudoModal = 0;
    D2D1_RECT_F areaRolavelModal{};

    // As duplicações abertas só para o modal mostrar miniatura de cada monitor.
    // Fecham quando ele fecha: manter duplicação de tudo aberta o tempo todo
    // custaria uma cópia por monitor por quadro, à toa.
    std::vector<std::unique_ptr<ScreenCapture>> previasDoModal;
    std::vector<ComPtr<ID3D11Texture2D>> quadrosDoModal;

    void abrirModal();
    void abrirConfig();
    void fecharModal();

    // Moldura comum aos dois modais: fundo escuro, cartao, cabecalho e abas.
    // Devolve o retangulo do corpo. O que muda de um para o outro e so o que
    // vai dentro - e por isso os dois sao identicos por construcao, e nao por
    // eu ter copiado as medidas de um para o outro e lembrado de manter.
    struct MolduraModal {
        D2D1_RECT_F cartao;
        D2D1_RECT_F corpo;
        float basePe;
    };
    MolduraModal desenharMoldura(int qualIcone, const std::wstring& titulo,
                                 const std::wstring& subtitulo, float alturaPe,
                                 const std::vector<std::wstring>& abas, int abaAtiva,
                                 std::vector<D2D1_RECT_F>& areasDasAbas);
    void desenharConfig();
    void confirmarModal();
    void desenharModal();
    void bombearPreviasDoModal();

    // Tela cheia: o palco ocupando a janela inteira, sem painel.
    //
    // É o que se quer quando a chamada vira "assistir alguém jogar" - e era a
    // única coisa que o cliente em Electron fazia e este não.
    bool telaCheia = false;
    WINDOWPLACEMENT lugarAntes{sizeof(WINDOWPLACEMENT)};
    void alternarTelaCheia();

    // O quadro mais recente da captura, para a prévia. A textura é da própria
    // duplicação e vale só até o próximo liberarQuadro().
    // Só a thread de captura toca isto. Ela é dona do quadro da duplicação, e
    // é ela que o libera - por isso a interface nunca desenha a partir daqui.
    ID3D11Texture2D* quadroAtual = nullptr;
    ComPtr<ID3D11Texture2D> ultimoQuadroTela;
    std::chrono::steady_clock::time_point ultimaCopiaPrevia{};

    // A prévia que a interface desenha é uma CÓPIA publicada pela thread de
    // captura, em rodízio de dois. Sem a cópia, a interface leria a textura da
    // duplicação enquanto a captura a devolve ao sistema no quadro seguinte -
    // que é ler memória que já não é nossa.
    //
    // CopyResource, e não o ColorConverter: BGRA para BGRA não é conversão
    // nenhuma, e o Video Processor da AMD recusa esse par - o
    // CreateVideoProcessorInputView devolvia E_INVALIDARG a cada quadro e a
    // prévia ficava preta. Cópia é trabalho de CopyResource.
    static constexpr int kBuffersPrevia = 2;
    ComPtr<ID3D11Texture2D> previaTex[kBuffersPrevia];
    uint32_t previaLargura = 0;
    uint32_t previaAltura = 0;
    int previaAtual = 0;
    std::mutex travaPrevia;
    ID3D11Texture2D* quadroPrevia = nullptr;

    // Captura e desenho compartilham a thread da interface - ver o comentário
    // em rodar(). A trava fica porque a recuperação de reset da GPU refaz a
    // captura, e nada pode estar dentro dela nesse momento.
    std::mutex travaCaptura;
    void refazerDispositivo();
    void reiniciarEncode();
    void pararEncodeSomente();

    ID3D11Texture2D* previaDaTela() {
        std::lock_guard t(travaPrevia);
        return quadroPrevia;
    }

    std::mutex travaPares;
    std::vector<Participante> pares;

    // Uma conexão de mídia por participante. Numa sala de N pessoas são N-1:
    // é a topologia em malha, a mesma dos outros clientes.
    std::mutex travaConexoes;
    std::map<std::string, std::shared_ptr<ConexaoPar>> conexoes;
    std::string meuId;
    std::atomic<bool> modoSfu{false};
    std::atomic<bool> conectado{false};

    // Botões, guardados entre o desenho e o clique.
    D2D1_RECT_F btMinimizar{}, btMaximizar{}, btFechar{};
    D2D1_RECT_F btEntrar{};
    // A linha "o que vai no ar" no painel: clicar abre o modal.
    D2D1_RECT_F btEscolher{};
    std::vector<D2D1_RECT_F> btQualidades;
    std::vector<D2D1_RECT_F> btTransmissoes;
    std::vector<std::string> idsTransmissoes;

    double fps = 0;
    int64_t quadrosNoSegundo = 0;
    std::chrono::steady_clock::time_point marcaFps = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point ultimoEncode = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point ultimoDesenho = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point proximaCaptura = std::chrono::steady_clock::now();

    void desenhar();
    void desenharBarraTitulo();
    void desenharEntrada();
    void desenharAoVivo();
    void clique(float x, float y);
    void tecla(wchar_t c);
    void colar();
    void bombearCaptura();
    bool comecarTransmissao();
    void pararTransmissao();
    void conectar();
    std::shared_ptr<ConexaoPar> abrirMidiaPara(const std::string& peerId);
    void tratarRepasse(const std::string& de, const Json& msg);
    void enviarQuadroParaTodos(const PacoteCodificado& pacote);
    void exibirQuadroDe(Transmissao& quem, ID3D11Texture2D* nv12, uint32_t largura,
                        uint32_t altura);

    Campo* campoFocado();
    void desenharCampo(Campo& campo, const std::wstring& rotulo);
    bool desenharBotao(const D2D1_RECT_F& area, const std::wstring& rotulo, bool destaque,
                       bool habilitado = true);
};

// ---------------------------------------------------------------- ciclo de vida

Aplicacao::Aplicacao() : d_(std::make_unique<Interno>()) {}
Aplicacao::~Aplicacao() = default;

namespace {

// WM_APP e a primeira faixa livre para mensagens da propria aplicacao.
constexpr UINT kMensagemDaBandeja = WM_APP + 1;

LRESULT CALLBACK procedimento(HWND janela, UINT msg, WPARAM w, LPARAM l) {
    auto* d = reinterpret_cast<Aplicacao::Interno*>(::GetWindowLongPtrW(janela, GWLP_USERDATA));

    if (d && ((msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
              (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
              msg == WM_SIZE || msg == WM_DPICHANGED || msg == WM_SHOWWINDOW ||
              msg == WM_SETFOCUS || msg == WM_KILLFOCUS)) {
        d->atualizarEntrada = true;
    }
    switch (msg) {
        case WM_DESTROY:
            if (d) d->bandeja.remover();
            ::PostQuitMessage(0);
            return 0;

        // Fechar a janela esconde; não encerra.
        //
        // Programa de chamada que morre ao fechar a janela é o comportamento
        // errado: fechar a janela do Discord no meio de uma conversa não
        // desliga o microfone. Aqui a transmissão morria junto, no meio da
        // chamada, e a única forma de continuar era deixar a janela aberta.
        //
        // Só esconde se a bandeja existir: sem ícone não haveria como trazer a
        // janela de volta, e o programa viraria um processo invisível que só o
        // gerenciador de tarefas mata.
        case WM_CLOSE:
            if (d && d->bandeja.existe() && !d->saindoDeVerdade) {
                ::ShowWindow(janela, SW_HIDE);
                if (!d->avisouDaBandeja) {
                    d->avisouDaBandeja = true;
                    d->bandeja.avisar(L"GreenLabs continua rodando",
                                      L"A transmissão segue no ar. Clique no ícone para abrir, "
                                      L"ou use o botão direito para sair.");
                }
                return 0;
            }
            break;

        case kMensagemDaBandeja:
            if (d && d->bandeja.tratar(janela, w, l)) return 0;
            break;

        // A moldura que o Windows desenha por cima da janela.
        //
        // A janela é WS_POPUP | WS_THICKFRAME: o THICKFRAME dá o
        // redimensionamento, mas junto vem uma moldura que o DWM pinta - e é
        // dela a linha clara no topo. Dizer que a área de cliente ocupa a
        // janela inteira faz a moldura sumir; o preço é que o
        // redimensionamento passa a ser nosso, no WM_NCHITTEST abaixo.
        case WM_NCCALCSIZE:
            if (w) {
                // Maximizada (fora de tela cheia F11): alinha exatamente com a
                // área de trabalho do monitor para NUNCA cobrir a barra de tarefas.
                if (::IsZoomed(janela) && !(d && d->telaCheia)) {
                    HMONITOR mon = ::MonitorFromWindow(janela, MONITOR_DEFAULTTONEAREST);
                    MONITORINFO mi{sizeof(MONITORINFO)};
                    if (mon && ::GetMonitorInfoW(mon, &mi)) {
                        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(l);
                        p->rgrc[0] = mi.rcWork;
                    }
                }
                return 0;
            }
            return ::DefWindowProcW(janela, msg, w, l);

        // Redimensionamento por conta própria, já que não há mais moldura para
        // o Windows testar. Só as bordas: o miolo continua sendo cliente, e a
        // faixa do título continua arrastando pelo WM_LBUTTONDOWN.
        case WM_NCHITTEST: {
            if (::IsZoomed(janela)) return HTCLIENT;

            RECT r{};
            ::GetWindowRect(janela, &r);
            const int x = GET_X_LPARAM(l);
            const int y = GET_Y_LPARAM(l);
            const int m = 6;  // margem de agarre, em pixels

            const bool esq = x < r.left + m;
            const bool dir = x >= r.right - m;
            const bool cima = y < r.top + m;
            const bool baixo = y >= r.bottom - m;

            if (cima && esq) return HTTOPLEFT;
            if (cima && dir) return HTTOPRIGHT;
            if (baixo && esq) return HTBOTTOMLEFT;
            if (baixo && dir) return HTBOTTOMRIGHT;
            if (cima) return HTTOP;
            if (baixo) return HTBOTTOM;
            if (esq) return HTLEFT;
            if (dir) return HTRIGHT;
            return HTCLIENT;
        }

        case WM_DPICHANGED: {
            const auto* area = reinterpret_cast<const RECT*>(l);
            ::SetWindowPos(janela, nullptr, area->left, area->top,
                           area->right - area->left, area->bottom - area->top,
                           SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        case WM_SIZE:
            if (d && w != SIZE_MINIMIZED) {
                d->render.redimensionar(LOWORD(l), HIWORD(l));
            }
            return 0;

        case WM_LBUTTONDOWN:
            if (d) {
                const float x = static_cast<float>(GET_X_LPARAM(l)) / d->render.escala();
                const float y = static_cast<float>(GET_Y_LPARAM(l)) / d->render.escala();
                // A faixa de cima arrasta a janela, como na barra de título do
                // Electron - menos onde há botão.
                if (y < tema::kAlturaTitulo && !dentro(d->btEngrenagem, x, y) &&
                    x < d->render.largura() - 3 * tema::kLarguraBotaoTitulo) {
                    ::ReleaseCapture();
                    ::SendMessageW(janela, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                    return 0;
                }
                d->clique(x, y);
            }
            return 0;

        // Duplo clique na barra de título maximiza/restaura (preservando a barra
        // de tarefas); duplo clique SOMENTE na área limpa de vídeo abre/fecha
        // tela cheia (F11) — nunca em botões da barra superior, modal ou controles
        // de áudio/ocultar/zoom do quadro.
        case WM_LBUTTONDBLCLK:
            if (d) {
                const float x = static_cast<float>(GET_X_LPARAM(l)) / d->render.escala();
                const float y = static_cast<float>(GET_Y_LPARAM(l)) / d->render.escala();
                if (!d->telaCheia && y < tema::kAlturaTitulo &&
                    x < d->render.largura() - 3 * tema::kLarguraBotaoTitulo) {
                    const bool maximizada = ::IsZoomed(janela);
                    ::ShowWindow(janela, maximizada ? SW_RESTORE : SW_MAXIMIZE);
                    return 0;
                }
                if (d->modalAberto()) {
                    d->clique(x, y);
                    return 0;
                }
                const float topoPalco =
                    d->telaCheia ? 0.0f : tema::kAlturaTitulo + 2 * tema::kEspaco + tema::kAlturaAcoes;
                // Clique duplo na barra de ações (ex.: botão de áudio) é tratado como clique normal.
                if (!d->telaCheia && y < topoPalco) {
                    d->clique(x, y);
                    return 0;
                }
                // Clique duplo em qualquer botão sobre o quadro (mute, ocultar, zoom, expandir)
                // NÃO pode disparar tela cheia!
                auto acertaBotaoQuadro = [&]() -> bool {
                    if (dentro(d->btExpandirQuadro, x, y)) return true;
                    for (const auto& r : d->btMutarQuadros) if (dentro(r, x, y)) return true;
                    for (const auto& r : d->btOcultarQuadros) if (dentro(r, x, y)) return true;
                    for (const auto& r : d->btResetZoomQuadros) if (dentro(r, x, y)) return true;
                    return false;
                };
                if (acertaBotaoQuadro()) {
                    d->clique(x, y);
                    return 0;
                }
                if (d->telaAtual == Tela::AoVivo && y >= topoPalco &&
                    (d->telaCheia ||
                     x < d->render.largura() -
                             (d->painelRecolhido ? 64.0f : tema::kLarguraPainelLateral) -
                             2 * tema::kEspaco)) {
                    d->alternarTelaCheia();
                }
            }
            return 0;

        // Guardar a posição a cada movimento é o que alimenta o realce do que
        // está sob o ponteiro. O arrasto do volume vem junto: sem ele só daria
        // para clicar num ponto, e volume é coisa que se acerta arrastando e
        // ouvindo.
        case WM_MOUSEMOVE:
            if (d) {
                d->mouseX = static_cast<float>(GET_X_LPARAM(l)) / d->render.escala();
                d->mouseY = static_cast<float>(GET_Y_LPARAM(l)) / d->render.escala();
                if (d->arrastandoVolume && (w & MK_LBUTTON)) d->ajustarVolumePor(d->mouseX);
                if (d->arrastandoVolumeStream && (w & MK_LBUTTON)) d->ajustarVolumeStreamPor(d->mouseX);
                if (d->arrastandoPan && (w & MK_LBUTTON)) {
                    auto& z = d->zoomsQuadros[d->chavePan];
                    if (z.zoom > 1.001f) {
                        const float dx = d->mouseX - d->panInicioMouseX;
                        const float dy = d->mouseY - d->panInicioMouseY;
                        const float areaW = d->areaPanAtiva.right - d->areaPanAtiva.left;
                        const float areaH = d->areaPanAtiva.bottom - d->areaPanAtiva.top;
                        const float maxX = (std::max)(0.0f, areaW * (z.zoom - 1.0f) * 0.5f);
                        const float maxY = (std::max)(0.0f, areaH * (z.zoom - 1.0f) * 0.5f);
                        z.panX = (std::max)(-maxX, (std::min)(maxX, d->panInicioX + dx));
                        z.panY = (std::max)(-maxY, (std::min)(maxY, d->panInicioY + dy));
                    }
                }

                // O Windows só manda WM_MOUSELEAVE para quem pediu, e o pedido
                // vale uma vez só - por isso é renovado a cada movimento.
                TRACKMOUSEEVENT rastro{sizeof(rastro), TME_LEAVE, janela, 0};
                ::TrackMouseEvent(&rastro);
            }
            return 0;

        // O ponteiro saiu da janela: nada mais está sob ele. Sem isto o último
        // botão apontado ficava aceso para sempre depois que a mão saía.
        case WM_MOUSELEAVE:
            if (d) { d->mouseX = -1; d->mouseY = -1; }
            return 0;

        case WM_MOUSEWHEEL:
            if (d) {
                // A coordenada da roda vem em tela, não em cliente.
                POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ::ScreenToClient(janela, &p);
                const auto x = static_cast<float>(p.x) / d->render.escala();
                const auto y = static_cast<float>(p.y) / d->render.escala();
                const float passos = static_cast<float>(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA;

                // Com o modal aberto a roda é dele: rolar o painel atrás de uma
                // janela modal é rolar o que não dá para ver.
                if (d->modal == Aplicacao::Interno::Modal::Config) {
                    const auto& area = d->areaRolavelConfig;
                    if (x >= area.left - 20 && x <= area.right + 20 && y >= area.top &&
                        y <= area.bottom) {
                        const float limite = d->alturaConteudoConfig - (area.bottom - area.top);
                        d->rolagemConfig -= passos * 48.0f;
                        if (d->rolagemConfig < 0) d->rolagemConfig = 0;
                        if (limite > 0 && d->rolagemConfig > limite) d->rolagemConfig = limite;
                        else if (limite <= 0) d->rolagemConfig = 0;
                    }
                } else if (d->modalAberto()) {
                    const auto& area = d->areaRolavelModal;
                    if (x >= area.left - 20 && x <= area.right + 20 && y >= area.top &&
                        y <= area.bottom) {
                        const float limite = d->alturaConteudoModal - (area.bottom - area.top);
                        d->rolagemModal -= passos * 48.0f;
                        if (d->rolagemModal < 0) d->rolagemModal = 0;
                        if (limite > 0 && d->rolagemModal > limite) d->rolagemModal = limite;
                        else if (limite <= 0) d->rolagemModal = 0;
                    }
                } else if (x >= d->areaRolavel.left && x <= d->areaRolavel.right &&
                           y >= d->areaRolavel.top && y <= d->areaRolavel.bottom) {
                    d->rolar(passos);
                } else if (d->telaAtual == Tela::AoVivo) {
                    // Zoom com a roda do mouse sobre qualquer quadro do palco (1.0x a 4.0x).
                    for (size_t i = 0; i < d->btQuadros.size() && i < d->chavesQuadros.size(); ++i) {
                        if (!dentro(d->btQuadros[i], x, y)) continue;
                        auto& z = d->zoomsQuadros[d->chavesQuadros[i]];
                        const float fator = (passos > 0) ? 1.15f : (1.0f / 1.15f);
                        z.zoom = (std::max)(1.0f, (std::min)(4.0f, z.zoom * fator));
                        if (z.zoom < 1.03f) {
                            z.zoom = 1.0f;
                            z.panX = 0.0f;
                            z.panY = 0.0f;
                        } else {
                            const float areaW = d->btQuadros[i].right - d->btQuadros[i].left;
                            const float areaH = d->btQuadros[i].bottom - d->btQuadros[i].top;
                            const float maxX = (std::max)(0.0f, areaW * (z.zoom - 1.0f) * 0.5f);
                            const float maxY = (std::max)(0.0f, areaH * (z.zoom - 1.0f) * 0.5f);
                            z.panX = (std::max)(-maxX, (std::min)(maxX, z.panX));
                            z.panY = (std::max)(-maxY, (std::min)(maxY, z.panY));
                        }
                        break;
                    }
                }
            }
            return 0;

        // Mãozinha em cima do que é clicável. O que decide é o desenho do
        // quadro anterior, que já sabe onde cada botão caiu.
        case WM_SETCURSOR:
            if (d && LOWORD(l) == HTCLIENT && d->sobreClicavel) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            return ::DefWindowProcW(janela, msg, w, l);

        case WM_LBUTTONUP:
            if (d) {
                if (d->arrastandoVolume) {
                    d->arrastandoVolume = false;
                    ::ReleaseCapture();
                    d->config.volume = d->volumeDaChamada;
                    d->config.salvar();
                }
                if (d->arrastandoVolumeStream) {
                    d->arrastandoVolumeStream = false;
                    ::ReleaseCapture();
                }
                if (d->arrastandoPan) {
                    d->arrastandoPan = false;
                    ::ReleaseCapture();
                }
            }
            return 0;

        // F11 entra e sai da tela cheia; Esc só sai. É o par que todo navegador
        // e todo reprodutor usa, e teclar Esc é o primeiro reflexo de quem se
        // vê preso numa janela sem bordas.
        case WM_KEYDOWN:
            if (d) {
                if (w == VK_ESCAPE && d->modalAberto()) { d->fecharModal(); return 0; }
                if (d->telaAtual == Tela::AoVivo) {
                    if (w == VK_F11) { d->alternarTelaCheia(); return 0; }
                    if (w == VK_ESCAPE && d->telaCheia) { d->alternarTelaCheia(); return 0; }
                }
            }
            return ::DefWindowProcW(janela, msg, w, l);

        case WM_CHAR:
            if (d) d->tecla(static_cast<wchar_t>(w));
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(l);
            mmi->ptMinTrackSize.x = 760;
            mmi->ptMinTrackSize.y = 480;
            // Janela WS_POPUP sem WS_CAPTION maximizaria sobre o monitor inteiro
            // (rcMonitor), escondendo a barra de tarefas como F11. Ajustar para
            // rcWork preserva a barra de tarefas em qualquer monitor e posição.
            HMONITOR mon = ::MonitorFromWindow(janela, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (mon && ::GetMonitorInfoW(mon, &mi)) {
                mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
                mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
                mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
                mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
                mmi->ptMaxTrackSize.x = mmi->ptMaxSize.x;
                mmi->ptMaxTrackSize.y = mmi->ptMaxSize.y;
            }
            return 0;
        }

        default:
            return ::DefWindowProcW(janela, msg, w, l);
    }
    return ::DefWindowProcW(janela, msg, w, l);
}

}  // namespace

const std::wstring& Aplicacao::motivoDaFalha() const { return d_->motivoFalha; }

bool Aplicacao::iniciar(const std::wstring& titulo, int largura, int altura,
                        const Inicial& inicial) {
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW classe{};
    classe.cbSize = sizeof(classe);
    // Sem CS_DBLCLKS o Windows nunca manda WM_LBUTTONDBLCLK: os dois cliques
    // chegam como dois cliques soltos, e o duplo clique do palco não existiria.
    classe.style = CS_DBLCLKS;
    classe.lpfnWndProc = procedimento;
    classe.hInstance = ::GetModuleHandleW(nullptr);
    classe.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    // O ícone do recurso vira o do arquivo sozinho, mas o da JANELA (barra de
    // tarefas e Alt+Tab) precisa ser dito à classe. Sem isto o Windows põe o
    // ícone genérico de aplicativo.
    classe.hIcon = ::LoadIconW(classe.hInstance, MAKEINTRESOURCEW(1));
    classe.hIconSm = classe.hIcon;
    classe.lpszClassName = kClasse;
    // Sem pincel de fundo: quem pinta é o Direct2D, e deixar o Windows apagar
    // antes causa piscada a cada redimensionamento.
    classe.hbrBackground = nullptr;
    ::RegisterClassExW(&classe);

    RECT trabalho{};
    if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &trabalho, 0)) {
        largura = std::min(largura, static_cast<int>(trabalho.right - trabalho.left));
        altura = std::min(altura, static_cast<int>(trabalho.bottom - trabalho.top));
    }
    d_->janela = ::CreateWindowExW(0, kClasse, titulo.c_str(),
                                   WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX,
                                   CW_USEDEFAULT, CW_USEDEFAULT, largura, altura, nullptr, nullptr,
                                   classe.hInstance, nullptr);
    if (!d_->janela) {
        erro("nao foi possivel criar a janela");
        d_->motivoFalha = L"Nao foi possivel criar a janela do aplicativo.";
        return false;
    }
    ::SetWindowLongPtrW(d_->janela, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(d_.get()));

    // A bandeja antes de qualquer coisa que possa esconder a janela: sem o
    // ícone, esconder seria perder o aplicativo.
    d_->bandeja.criar(d_->janela, kMensagemDaBandeja, L"GreenLabs");
    d_->bandeja.aoAbrir = [d = d_.get()] {
        ::ShowWindow(d->janela, SW_SHOW);
        ::ShowWindow(d->janela, SW_RESTORE);
        ::SetForegroundWindow(d->janela);
    };
    d_->bandeja.aoSair = [d = d_.get()] {
        d->saindoDeVerdade = true;
        ::PostMessageW(d->janela, WM_CLOSE, 0, 0);
    };

    // Preferências guardadas: ninguém quer digitar o endereço do servidor
    // toda vez que abre o aplicativo.
    d_->config = Config::carregar();
    d_->campoNome.valor = paraW(d_->config.nome);
    d_->campoSala.valor = paraW(d_->config.sala);
    d_->campoServidor.valor = paraW(d_->config.servidor);
    d_->qualidadeEscolhida =
        (d_->config.qualidade >= 0 &&
         d_->config.qualidade < static_cast<int>(std::size(kQualidades)))
            ? d_->config.qualidade
            : 4;
    d_->audioLigado = d_->config.audio;
    d_->volumeDaChamada = (d_->config.volume >= 0 && d_->config.volume <= 100) ? d_->config.volume : 100;
    d_->alto.definirVolume(static_cast<float>(d_->volumeDaChamada) / 100.0f);

    // A lista de câmeras é montada agora, mas nenhuma é aberta: enumerar não
    // acende a luzinha de ninguém. A escolhida só é aberta quando a
    // transmissão começa.
    d_->divisoes = d_->config.divisoes;
    d_->telasLigadas = d_->config.telas;

    // Primeira abertura: a tela principal já vem marcada.
    //
    // Sem isto o aplicativo abre sem nada escolhido, e apertar TRANSMITIR não
    // faz nada até a pessoa entrar no modal e marcar alguma coisa - o que é
    // exigir uma decisão antes de mostrar que o programa funciona. Mostrar a
    // tela é o motivo de ele existir; que seja o padrão.
    if (d_->config.telas.empty() && d_->config.cameras.empty()) {
        d_->telasLigadas = {0};
    }

    d_->cameras = CameraCapture::listar();
    for (const auto& c : d_->cameras) {
        info("camera encontrada: {} ({})", c.nome, c.id);
    }
    if (d_->cameras.empty()) info("nenhuma camera no computador");

    d_->monitores = ScreenCapture::listarMonitores();
    if (d_->monitores.empty()) {
        erro("nenhum monitor encontrado");
        d_->motivoFalha =
            L"Nenhum monitor ligado a placa de video foi encontrado.\n\n"
            L"Isso costuma acontecer com acesso remoto ou com a tela desconectada.";
        return false;
    }

    // Falha aqui e do dispositivo D3D11, nao da duplicacao: a captura em si
    // pode nao estar disponivel agora e o aplicativo continua funcionando.
    if (!d_->tela.iniciar(0)) {
        d_->motivoFalha =
            L"Nao foi possivel preparar o Direct3D 11 no monitor principal.";
        return false;
    }
    if (!d_->render.iniciar(d_->janela, d_->tela.dispositivo())) {
        d_->motivoFalha =
            L"Nao foi possivel iniciar o desenho da interface (Direct2D).";
        return false;
    }

    if (!d_->tela.capturando()) {
        aviso("comecando sem captura de tela; sera aberta quando der");
    }

    // A câmera guardada abre junto com o dispositivo, e não só quando a
    // transmissão começa: quem deixou a câmera ligada da última vez espera
    // se ver na tela ao abrir o programa, não depois de apertar TRANSMITIR.
    d_->reabrirCameras();

    Signaling::Ouvintes ouvintes;
    // Saida de audio e decodificador de pe antes de qualquer pacote chegar.
    // Abrir COM e criar thread dentro do callback da rede e trabalho pesado no
    // pior lugar possivel.
    //
    // Sem condicao: o botao de audio decide o que EU mando, nao o que eu ouco.
    // Desligar o proprio microfone do sistema e uma escolha; deixar de ouvir
    // quem esta do outro lado nunca foi pedido por ninguem.
    if (!d_->alto.iniciar()) {
        aviso("saida de audio indisponivel no inicio; tentara novamente quando chegar audio");
    }

    ouvintes.aoSaberDoModo = [this](bool sfu) {
        d_->modoSfu.store(sfu);
        if (sfu) info("servidor retransmitindo: nao vou oferecer para os participantes");
    };
    ouvintes.aoEntrar = [this](const std::string& eu, const std::vector<Participante>& pares) {
        {
            std::lock_guard trava(d_->travaPares);
            d_->meuId = eu;
            d_->pares = pares;
        }
        d_->conectado.store(true);
        d_->telaAtual = Tela::AoVivo;

        // Chegamos numa sala que já tinha gente: nós é que oferecemos. Em modo
        // retransmissor, não: quem negocia mídia é o servidor, e oferecer
        // direto fazia a mesma tela chegar duas vezes do outro lado - uma pelo
        // servidor, que funciona, e outra direta, que falha e fica preta.
        if (d_->transmitindo && !d_->modoSfu.load()) {
            for (const auto& p : pares) {
                if (auto conexao = d_->abrirMidiaPara(p.id)) conexao->oferecer();
            }
        }
    };
    ouvintes.aoChegarAlguem = [this](const Participante& p) {
        {
            std::lock_guard trava(d_->travaPares);
            d_->pares.push_back(p);
        }
        // Quem CHEGA é quem oferece - é o que o cliente web e o de Electron
        // fazem, e seguir a mesma regra evita os dois lados oferecerem ao mesmo
        // tempo. Aqui só preparamos a conexão com a faixa pronta, para poder
        // responder à oferta que vem em seguida.
        if (d_->transmitindo && !d_->modoSfu.load()) {
            d_->abrirMidiaPara(p.id);
            d_->encoder.pedirQuadroChave();
        }
    };
    ouvintes.aoSairAlguem = [this](const std::string& id) {
        {
            std::lock_guard trava(d_->travaPares);
            std::erase_if(d_->pares, [&](const Participante& p) { return p.id == id; });
        }
        std::lock_guard trava(d_->travaConexoes);
        d_->conexoes.erase(id);
    };

    ouvintes.aoRepasse = [this](const std::string& de, const Json& msg) {
        d_->tratarRepasse(de, msg);
    };
    ouvintes.aoCair = [this](const std::string& motivo) {
        d_->conectado.store(false);
        d_->aviso = L"A conexão caiu: " + paraW(motivo);
        d_->telaAtual = Tela::Entrada;
    };
    d_->sinal.definirOuvintes(std::move(ouvintes));

    if (!inicial.nome.empty()) d_->campoNome.valor = paraW(inicial.nome);
    if (!inicial.sala.empty()) d_->campoSala.valor = paraW(inicial.sala);
    if (!inicial.servidor.empty()) {
        d_->campoServidor.valor = paraW(inicial.servidor);
        d_->conectar();
        if (inicial.transmitirJa) d_->comecarTransmissao();
    }

    ::ShowWindow(d_->janela, SW_SHOW);
    return true;
}

// Refaz tudo que estava preso ao dispositivo D3D11 depois de um reset da GPU.
//
// Roda na thread da interface, com a captura travada: nada pode estar dentro do
// encoder ou da duplicação enquanto os dois são recriados.
void Aplicacao::Interno::refazerDispositivo() {
    gl::aviso("a GPU foi reiniciada; refazendo o video");

    const bool estavaTransmitindo = transmitindo;
    pararEncodeSomente();
    fecharJanelasCapturadas();
    soltarCamerasDoDispositivo();

    {
        std::lock_guard travaTela(travaCaptura);

        // Tudo que guarda ponteiro do dispositivo velho some primeiro. Deixar
        // qualquer um vivo faz a recriação falhar por referência pendurada.
        quadroAtual = nullptr;
        ultimoQuadroTela.Reset();
        {
            std::lock_guard t(travaPrevia);
            quadroPrevia = nullptr;
        }
        for (auto& t : previaTex) t.Reset();
        previaLargura = 0;
        previaAltura = 0;
        cursorPronto = false;

        pararDecodificacao();
        decodificador.parar();

        {
            std::lock_guard t(travaTransmissoes);
            transmissoes.clear();
            noPalco.clear();
        }

        render.liberar();
        if (!tela.iniciar(static_cast<uint32_t>(monitorEscolhido))) {
            erro("nao foi possivel refazer a captura depois do reset da GPU");
            return;
        }
        if (!render.iniciar(janela, tela.dispositivo())) {
            erro("nao foi possivel refazer a interface depois do reset da GPU");
            return;
        }
    }

    {
        std::lock_guard trava(travaFilaVideo);
        aceitarVideo = true;
    }
    reabrirCameras();

    // A thread do decodificador renasce sozinha no próximo quadro que chegar:
    // é o mesmo caminho da primeira vez.
    if (estavaTransmitindo) comecarTransmissao();
    info("video refeito depois do reset da GPU");
}

int Aplicacao::rodar() {
    MSG msg{};
    for (;;) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                d_->pararTransmissao();
                d_->pararDecodificacao();
                d_->fecharJanelasCapturadas();
                d_->hospedeiro.parar();
                // A camera segue aberta fora do ar, para a previa. Fechar aqui
                // e o que apaga a luzinha ao sair do programa.
                d_->soltarCamerasDoDispositivo();
                d_->sinal.sair();
                return static_cast<int>(msg.wParam);
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }

        // Captura na thread da interface, e é de propósito.
        //
        // Já tentei numa thread separada, que é o desenho mais bonito. Não
        // funciona aqui: SetMultithreadProtected torna cada CHAMADA D3D
        // atômica, mas não torna uma SEQUÊNCIA atômica. O compositor do cursor
        // faz OMSetRenderTargets seguido de Draw; o Direct2D faz a sequência
        // dele. Em threads diferentes sobre o mesmo contexto imediato as duas
        // se intercalam, o estado do pipeline vira lixo, e o driver pendura a
        // GPU - DXGI_ERROR_DEVICE_HUNG em poucos segundos, sem nem haver
        // conexão aberta.
        //
        // Fazer certo com thread separada exigiria contexto próprio para cada
        // uma, ou uma trava em volta de cada sequência. Enquanto isso não
        // existe, as duas ficam aqui: bombearCaptura já respeita o fps
        // escolhido, então isto custa 30 passagens por segundo, não mais.
        // Antes de capturar: se o monitor mudou de resolução, o conversor e o
        // encoder ainda estão montados para o tamanho de antes.
        if (d_->precisaRemontar) d_->remontarVideo();

        const bool visivel = !::IsIconic(d_->janela) && ::IsWindowVisible(d_->janela);
        const bool entrada = d_->telaAtual == Tela::Entrada && !d_->transmitindo && !d_->modalAberto();
        if (d_->transmitindo || (visivel && !entrada)) d_->bombearCaptura();

        // As miniaturas do modal so andam enquanto ele esta aberto.
        if (visivel && d_->modalAberto()) d_->bombearPreviasDoModal();

        // A GPU pode ser reiniciada pelo Windows a qualquer momento - driver
        // que trava, atualização, jogo pesado abrindo. Quando isso acontece,
        // TODO objeto preso ao dispositivo antigo morre junto, e antes o
        // programa ficava batendo num dispositivo que não existia mais,
        // enchendo o log e mostrando uma tela parada. Refazer é o certo, e é o
        // que o navegador faz.
        if (d_->render.dispositivoPerdido()) d_->refazerDispositivo();

        const auto agora = std::chrono::steady_clock::now();
        if (entrada) {
            // Os eventos de janela acordam o laço. O prazo cobre o cursor e avisos assíncronos.
            const auto intervalo = std::chrono::milliseconds(d_->atualizarEntrada ? 16 : 250);
            if (visivel && agora - d_->ultimoDesenho >= intervalo) {
                d_->ultimoDesenho = agora;
                d_->atualizarEntrada = false;
                d_->desenhar();
            }
            const DWORD espera = visivel && d_->atualizarEntrada ? 16 : 250;
            ::MsgWaitForMultipleObjectsEx(0, nullptr, espera, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        d_->atualizarEntrada = true;

        // Cadência inteligente da UI: 60Hz quando recebendo vídeo remoto ou
        // interagindo (arrastando slider/pan); 30Hz quando transmitindo em 60fps
        // sem vídeo remoto para deixar máxima folga de GPU/CPU ao encoder.
        bool temRemoto = false;
        {
            std::lock_guard t(d_->travaTransmissoes);
            temRemoto = !d_->transmissoes.empty();
        }
        const bool interagindo = d_->arrastandoVolume || d_->arrastandoVolumeStream || d_->arrastandoPan;
        const int fpsUi = (d_->transmitindo && !temRemoto && !interagindo &&
                           kQualidades[d_->qualidadeEscolhida].fps >= 60)
                              ? 30
                              : 60;
        const auto intervaloUi = std::chrono::microseconds(1'000'000 / fpsUi);

        if (visivel && agora - d_->ultimoDesenho >= intervaloUi) {
            d_->ultimoDesenho = agora;
            d_->desenhar();
        } else {
            // Com timeBeginPeriod(1), 1ms devolve a fatia sem estourar 16.6ms.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

// ---------------------------------------------------------------- captura

void Aplicacao::Interno::bombearCaptura() {
    // Ritmo fixo, e o ritmo vale para a captura inteira - não só para o encode.
    //
    // Aqui estava o pior gargalo do programa. Esta função era chamada a cada
    // volta do laço principal, e só o encode respeitava o fps escolhido: o
    // AcquireNextFrame e a composição do cursor rodavam sempre. Com a tela
    // mudando, a duplicação devolve quadro na hora, então o laço girava solto
    // martelando o dispositivo D3D centenas de vezes por segundo para produzir
    // 30 quadros úteis.
    //
    // E o dispositivo é um só: a captura, o conversor, o encoder, o
    // decodificador do vídeo que chega e o desenho da interface compartilham
    // ele. Com a proteção multithread ligada (que o decodificador exige para
    // usar a GPU), toda chamada D3D passa por uma trava única. Transmitir
    // sozinho ia bem, receber sozinho ia bem, e os dois juntos se atropelavam
    // nessa trava - que é exatamente o que se via como tela e áudio travando.
    //
    // Capturando no ritmo certo, o dispositivo fica livre o resto do tempo.
    //
    // Cadência agendada, e não "tempo decorrido desde a última". A diferença
    // decide o fps: este laço roda a cada ~16,6 ms porque o desenho espera o
    // vsync, e perguntar "já passaram 33,3 ms?" a cada 16,6 ms responde 33,3 ou
    // 50 conforme a fase - o que dava os 17 quadros por segundo em vez de 30.
    //
    // Somando o intervalo ao alvo anterior, a cadência não escorrega. O ajuste
    // no fim é para quando a máquina atrasa de verdade: sem ele, o alvo ficaria
    // no passado e a captura tentaria recuperar em rajada.
    const int alvoFps = transmitindo ? kQualidades[qualidadeEscolhida].fps : 30;
    const auto intervalo = std::chrono::microseconds(1'000'000 / alvoFps);
    const auto agoraCaptura = std::chrono::steady_clock::now();

    if (agoraCaptura < proximaCaptura) return;
    proximaCaptura += intervalo;
    if (proximaCaptura < agoraCaptura) proximaCaptura = agoraCaptura + intervalo;

    std::lock_guard travaTela(travaCaptura);

    if (quadroAtual) {
        tela.liberarQuadro();
        quadroAtual = nullptr;
    }

    // Telas extras primeiro, e cada quadro novo vira uma cópia própria.
    //
    // A textura que a duplicação entrega vale só até a próxima leitura, e ela
    // só entrega quando AQUELA tela muda. Compondo direto da textura
    // emprestada, um monitor parado sumiria do quadro seguinte - piscando entre
    // a imagem e preto conforme a outra tela se mexesse.
    if (copiasExtras.size() != telasExtras.size()) copiasExtras.resize(telasExtras.size());
    for (size_t i = 0; i < telasExtras.size(); ++i) {
        QuadroCapturado extra;
        const auto estado = telasExtras[i]->proximoQuadro(0, extra);
        if (estado == ResultadoQuadro::PrecisaReiniciar) {
            telasExtras[i]->reiniciar();
            continue;
        }
        if (estado != ResultadoQuadro::Ok || !extra.textura) continue;

        D3D11_TEXTURE2D_DESC origem{};
        extra.textura->GetDesc(&origem);
        if (copiasExtras[i]) {
            D3D11_TEXTURE2D_DESC atual{};
            copiasExtras[i]->GetDesc(&atual);
            if (atual.Width != origem.Width || atual.Height != origem.Height) {
                copiasExtras[i].Reset();
            }
        }
        if (!copiasExtras[i]) {
            D3D11_TEXTURE2D_DESC nova = origem;
            nova.Usage = D3D11_USAGE_DEFAULT;
            // Sem flag de ligação: esta textura só é destino de cópia e entrada
            // do Video Processor, e SHADER_RESOURCE aqui faria a placa da AMD
            // recusar a entrada - a mesma armadilha da textura do decodificador.
            nova.BindFlags = 0;
            nova.CPUAccessFlags = 0;
            nova.MiscFlags = 0;
            nova.MipLevels = 1;
            nova.ArraySize = 1;
            tela.dispositivo()->CreateTexture2D(&nova, nullptr, &copiasExtras[i]);
        }
        if (copiasExtras[i]) {
            tela.contexto()->CopyResource(copiasExtras[i].Get(), extra.textura);
        }
        telasExtras[i]->liberarQuadro();
    }

    // Captura janelas selecionadas (sempre no ritmo do alvoFps).
    if (quadrosJanelas.size() != janelasCapturadas.size()) {
        quadrosJanelas.resize(janelasCapturadas.size(), nullptr);
    }
    bool algumaJanelaAtualizou = false;
    for (size_t i = 0; i < janelasCapturadas.size(); ++i) {
        ID3D11Texture2D* tex = janelasCapturadas[i]->capturarQuadro();
        quadrosJanelas[i] = tex;
        if (tex) algumaJanelaAtualizou = true;
    }

    auto publicarPrevia = [&](ID3D11Texture2D* origemTex) {
        if (!origemTex) return;
        // Sem cópia de prévia quando a janela está minimizada ou oculta na bandeja.
        if (::IsIconic(janela) || !::IsWindowVisible(janela)) return;
        // Em 60fps, a prévia local na UI basta em ~30fps (quem assiste recebe
        // 60fps reais direto do encoder), cortando cópias GPU pela metade.
        if (transmitindo && alvoFps >= 60 && modal != Modal::Fonte &&
            agoraCaptura - ultimaCopiaPrevia < std::chrono::milliseconds(32)) {
            return;
        }
        ultimaCopiaPrevia = agoraCaptura;

        D3D11_TEXTURE2D_DESC origem{};
        origemTex->GetDesc(&origem);

        if (previaLargura != origem.Width || previaAltura != origem.Height) {
            for (auto& t : previaTex) t.Reset();
            {
                std::lock_guard t(travaPrevia);
                quadroPrevia = nullptr;
            }
            previaLargura = origem.Width;
            previaAltura = origem.Height;
        }

        previaAtual = (previaAtual + 1) % kBuffersPrevia;
        ComPtr<ID3D11Texture2D>& destino = previaTex[previaAtual];

        if (!destino) {
            D3D11_TEXTURE2D_DESC nova = origem;
            nova.Usage = D3D11_USAGE_DEFAULT;
            nova.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            nova.CPUAccessFlags = 0;
            nova.MiscFlags = 0;
            nova.MipLevels = 1;
            nova.ArraySize = 1;
            tela.dispositivo()->CreateTexture2D(&nova, nullptr, &destino);
        }

        if (destino) {
            tela.contexto()->CopyResource(destino.Get(), origemTex);
            std::lock_guard t(travaPrevia);
            quadroPrevia = destino.Get();
        }
    };

    auto codificarSeTransmitindo = [&](ID3D11Texture2D* texPrincipal) {
        if (!transmitindo) return;
        ultimoEncode = agoraCaptura;

        auto& entradas = entradasVideo;
        entradas.clear();
        entradas.reserve(2 + telasExtras.size() + quadrosJanelas.size() + camerasAbertas.size());
        if (telaLigada(monitorEscolhido)) entradas.push_back(texPrincipal);
        for (auto& copia : copiasExtras) entradas.push_back(copia.Get());
        for (auto* jtex : quadrosJanelas) entradas.push_back(jtex);
        for (auto& c : camerasAbertas) {
            if (c->captura.ativa()) entradas.push_back(c->captura.quadro());
        }

        if (auto* nv12 = conversor.compor(entradas)) {
            encoder.codificar(nv12,
                              std::chrono::duration_cast<std::chrono::microseconds>(
                                  agoraCaptura.time_since_epoch())
                                  .count());
        }
    };

    bool telaEntregou = false;
    QuadroCapturado quadro;
    // Timeout 0ms quando transmitindo: nunca desperdiça 4ms bloqueado no DXGI
    // quando a tela está estática — reutiliza o último quadro na GPU e mantém
    // cadência exata de 60fps.
    const uint32_t prazoDxgi = transmitindo ? 0u : 2u;
    switch (tela.proximoQuadro(prazoDxgi, quadro)) {
        case ResultadoQuadro::Ok: {
            telaEntregou = true;
            quadrosNoSegundo += 1;

            if (quadro.largura != larguraMontada || quadro.altura != alturaMontada) {
                if (larguraMontada != 0) {
                    info("a captura mudou de {}x{} para {}x{}; refazendo o video",
                         larguraMontada, alturaMontada, quadro.largura, quadro.altura);
                    precisaRemontar = true;
                }
                larguraMontada = quadro.largura;
                alturaMontada = quadro.altura;
                cursorPronto = false;
            }

            if (!cursorPronto) {
                const auto& m = tela.monitor();
                cursorPronto = cursor.iniciar(tela.dispositivo(), tela.contexto(),
                                              m.larguraFisica(), m.alturaFisica());
            }
            if (cursorPronto && quadro.formaMudou) cursor.definirForma(tela.formaDoCursor());

            quadroAtual = cursorPronto ? cursor.compor(quadro.textura, quadro.cursorVisivel,
                                                       quadro.cursorX, quadro.cursorY)
                                       : quadro.textura;

            // Guarda cópia reutilizada na GPU do último quadro válido da tela
            // para sustentar cadência constante de 60fps mesmo em quadros estáticos.
            if (transmitindo && telaLigada(monitorEscolhido) && quadroAtual) {
                D3D11_TEXTURE2D_DESC orig{};
                quadroAtual->GetDesc(&orig);
                if (ultimoQuadroTela) {
                    D3D11_TEXTURE2D_DESC cur{};
                    ultimoQuadroTela->GetDesc(&cur);
                    if (cur.Width != orig.Width || cur.Height != orig.Height) {
                        ultimoQuadroTela.Reset();
                    }
                }
                if (!ultimoQuadroTela) {
                    D3D11_TEXTURE2D_DESC nova = orig;
                    nova.Usage = D3D11_USAGE_DEFAULT;
                    nova.BindFlags = 0;
                    nova.CPUAccessFlags = 0;
                    nova.MiscFlags = 0;
                    nova.MipLevels = 1;
                    nova.ArraySize = 1;
                    tela.dispositivo()->CreateTexture2D(&nova, nullptr, &ultimoQuadroTela);
                }
                if (ultimoQuadroTela) {
                    tela.contexto()->CopyResource(ultimoQuadroTela.Get(), quadroAtual);
                }
            }

            if (telaLigada(monitorEscolhido) || janelasCapturadas.empty()) {
                publicarPrevia(quadroAtual);
            } else if (!quadrosJanelas.empty() && quadrosJanelas[0]) {
                publicarPrevia(quadrosJanelas[0]);
            }

            codificarSeTransmitindo(quadroAtual);
            break;
        }
        case ResultadoQuadro::PrecisaReiniciar:
            tela.reiniciar();
            break;
        default:
            break;
    }

    // Se a duplicação não teve mudança neste instante (tela parada ou
    // transmitindo apenas janelas/câmeras), sustenta cadência exata do preset
    // usando o último quadro da GPU (zero bloqueio).
    if (!telaEntregou &&
        (algumaJanelaAtualizou ||
         (transmitindo && (!telaLigada(monitorEscolhido) || ultimoQuadroTela != nullptr)))) {
        if (transmitindo || algumaJanelaAtualizou) quadrosNoSegundo += 1;
        if (!telaLigada(monitorEscolhido) && !quadrosJanelas.empty() && quadrosJanelas[0]) {
            publicarPrevia(quadrosJanelas[0]);
        }
        codificarSeTransmitindo(ultimoQuadroTela.Get());
    }

    if (audioLigado && chamadasAudio.load() > 0) {
        const auto agoraA = std::chrono::steady_clock::now();
        if (agoraA - marcaAudio >= std::chrono::seconds(5)) {
            marcaAudio = agoraA;
            info("audio na thread de tempo real: pico {} us, media {} us, {} chamadas",
                 picoAudioUs.load(),
                 somaAudioUs.load() / static_cast<int64_t>(chamadasAudio.load()),
                 chamadasAudio.load());
        }
    }

    // Relatório do caminho de recepção, de dois em dois segundos enquanto
    // chega vídeo. "Está travando" não diz onde trava; isto diz.
    const auto agoraVideo = std::chrono::steady_clock::now();
    if (videoChegou.load() > 0 && agoraVideo - marcaVideo >= std::chrono::seconds(2)) {
        const double seg = std::chrono::duration<double>(agoraVideo - marcaVideo).count();
        const uint64_t chegou = videoChegou.exchange(0);
        const uint64_t decodou = videoDecodado.exchange(0);
        const uint64_t soma = videoDecodeUsSoma.exchange(0);
        info("video recebido: {:.1f}/s chegando, {:.1f}/s decodando | fila pico {} | "
             "decode media {} us, pico {} us | descartes {}",
             chegou / seg, decodou / seg, videoPicoFila.exchange(0),
             decodou ? soma / decodou : 0, videoDecodeUsPico.exchange(0),
             videoDescartes.exchange(0));
        marcaVideo = agoraVideo;

        if (alto.ativo()) {
            const auto a = alto.estatisticas();
            info("audio recebido: fila {} ms | velocidade {:.4f} | faltas {} | recargas {}",
                 a.filaMs, a.velocidade, a.faltas, a.recargas);
        }
    }

    const auto agora = std::chrono::steady_clock::now();
    const auto decorrido = std::chrono::duration<double>(agora - marcaFps).count();
    if (decorrido >= 1.0) {
        fps = quadrosNoSegundo / decorrido;
        quadrosNoSegundo = 0;
        marcaFps = agora;
    }
}

bool Aplicacao::Interno::comecarTransmissao() {
    // A trava da captura vale para tudo que a thread de captura usa - e ela usa
    // o conversor e o encoder, não só a duplicação. Sem isto, clicar em entrar
    // recriava o encoder enquanto a outra thread estava dentro dele, e o
    // aplicativo parava ali mesmo.
    //
    // Só a thread da interface chama esta função, e nenhuma chamada vem de
    // dentro da própria trava: a troca de monitor solta antes de chegar aqui.
    std::lock_guard travaTela(travaCaptura);

    const Qualidade& q = kQualidades[qualidadeEscolhida];

    // Telas extras e janelas individuais abrem ANTES da conta do tamanho: é o
    // tamanho delas que entra na soma.
    abrirTelasExtras();
    abrirJanelasCapturadas();

    // Uma entrada por imagem que vai no quadro, na ordem em que serão
    // compostas e na MESMA ordem em que bombearCaptura vai entregá-las.
    struct Fonte {
        double largura;   // já normalizada para a altura comum
        double altura;
        uint32_t graus;
    };
    std::vector<Fonte> fontes;

    const bool principalLigada = telaLigada(monitorEscolhido);
    if (principalLigada) {
        const auto& m = tela.monitor();
        fontes.push_back({static_cast<double>(m.largura), static_cast<double>(m.altura), m.graus});
    }
    for (const auto& extra : telasExtras) {
        if (!extra->capturando()) continue;
        const auto& e = extra->monitor();
        fontes.push_back({static_cast<double>(e.largura), static_cast<double>(e.altura), e.graus});
    }
    for (const auto& j : janelasCapturadas) {
        if (!j->ativa() || j->largura() == 0 || j->altura() == 0) continue;
        fontes.push_back({static_cast<double>(j->largura()), static_cast<double>(j->altura()), 0});
    }

    const size_t quantasTelas = fontes.size();

    // As câmeras entram como fonte quando não há tela nenhuma: aí são elas a
    // imagem. Com tela, elas vão nos cantos, o que é calculado depois.
    std::vector<CameraAberta*> camerasNoQuadro;
    for (auto& c : camerasAbertas) {
        if (c->captura.ativa()) camerasNoQuadro.push_back(c.get());
    }

    if (quantasTelas == 0 && camerasNoQuadro.empty()) {
        aviso = L"Escolha o que transmitir.";
        return false;
    }

    if (quantasTelas == 0) {
        for (auto* c : camerasNoQuadro) {
            fontes.push_back({static_cast<double>(c->captura.largura()),
                              static_cast<double>(c->captura.altura()), 0});
        }
    }

    // Larguras alinhadas por uma altura comum.
    //
    // Lado a lado sem isso, uma imagem fica flutuando com faixa preta em cima
    // ou embaixo. A altura comum é a maior das lógicas; cada imagem contribui
    // com a largura que a proporção dela pede nessa altura.
    double alturaComum = 0;
    for (const auto& f : fontes) alturaComum = (std::max)(alturaComum, f.altura);
    if (alturaComum <= 0) {
        aviso = L"Não foi possível medir o que transmitir.";
        return false;
    }

    double larguraTotal = 0;
    for (auto& f : fontes) {
        f.largura = f.largura * alturaComum / f.altura;
        larguraTotal += f.largura;
    }

    // A saída respeita a proporção do conjunto, dentro do que a qualidade
    // permite. E nunca AMPLIA: sem o teto em 1, um monitor 1024x768 no preset
    // de 1080p era esticado para 1440x1080 - mais pixels para codificar, mais
    // banda gasta, e a mesma imagem, borrada. A qualidade é um limite, não uma
    // meta.
    const double escala =
        (std::min)(1.0, (std::min)(static_cast<double>(q.largura) / larguraTotal,
                                   static_cast<double>(q.altura) / alturaComum));
    const uint32_t saidaL = static_cast<uint32_t>(larguraTotal * escala) & ~1u;
    const uint32_t saidaA = static_cast<uint32_t>(alturaComum * escala) & ~1u;

    // A ENTRADA do conversor é o tamanho FÍSICO da primeira imagem - é só uma
    // dica de tamanho para o Video Processor, e cada fluxo diz o resto.
    uint32_t entradaL = saidaL;
    uint32_t entradaA = saidaA;
    if (principalLigada) {
        entradaL = tela.monitor().larguraFisica();
        entradaA = tela.monitor().alturaFisica();
    } else if (!janelasCapturadas.empty() && janelasCapturadas.front()->largura() > 0) {
        entradaL = janelasCapturadas.front()->largura();
        entradaA = janelasCapturadas.front()->altura();
    } else if (!camerasNoQuadro.empty()) {
        entradaL = camerasNoQuadro.front()->captura.largura();
        entradaA = camerasNoQuadro.front()->captura.altura();
    }

    if (!conversor.iniciar(tela.dispositivo(), tela.contexto(), entradaL, entradaA, saidaL, saidaA,
                           ColorConverter::Saida::Nv12, 0)) {
        aviso = L"Não foi possível preparar a conversão de cor.";
        return false;
    }

    // Onde cada imagem cai. O giro vai por pedaço: um monitor em pé ao lado de
    // um deitado é o caso comum de quem tem dois.
    std::vector<ColorConverter::Pedaco> pedacos;
    double x = 0;
    for (const auto& f : fontes) {
        ColorConverter::Pedaco pedaco;
        pedaco.esquerda = static_cast<int32_t>(x * escala);
        pedaco.topo = 0;
        pedaco.direita = static_cast<int32_t>((x + f.largura) * escala);
        pedaco.baixo = static_cast<int32_t>(saidaA);
        pedaco.graus = f.graus;
        pedacos.push_back(pedaco);
        x += f.largura;
    }

    // Com tela, as câmeras vão numa fileira no canto de baixo à direita, da
    // direita para a esquerda. Sem tela elas já são as fontes acima.
    if (quantasTelas > 0 && !camerasNoQuadro.empty()) {
        // Quanto mais coisa no quadro, menor cada câmera: um quarto da largura
        // numa composição de dois monitores já é meia tela.
        const double fatia = 4.0 + 2.0 * static_cast<double>(quantasTelas - 1) +
                             1.0 * static_cast<double>(camerasNoQuadro.size() - 1);
        const int32_t margem = static_cast<int32_t>(saidaL / 48);
        const int32_t larguraCam = static_cast<int32_t>(saidaL / fatia);

        int32_t direita = static_cast<int32_t>(saidaL) - margem;
        for (auto* c : camerasNoQuadro) {
            const int32_t alturaCam = static_cast<int32_t>(static_cast<double>(larguraCam) *
                                                           c->captura.altura() /
                                                           c->captura.largura());
            ColorConverter::Pedaco canto;
            canto.direita = direita;
            canto.baixo = static_cast<int32_t>(saidaA) - margem;
            canto.esquerda = direita - larguraCam;
            canto.topo = canto.baixo - alturaCam;
            pedacos.push_back(canto);
            direita = canto.esquerda - margem / 2;
        }
    }

    if (pedacos.size() > 1 && !conversor.prepararComposicao(pedacos)) {
        // A placa não deu conta de compor. Cai para a primeira imagem sozinha,
        // que é melhor do que não transmitir nada.
        gl::aviso("nao foi possivel compor {} imagens; indo so com a primeira", pedacos.size());
        fecharTelasExtras();
        conversor.desligarComposicao();
    }

    info("transmitindo {} tela(s) e {} camera(s): {}x{}", quantasTelas, camerasNoQuadro.size(),
         saidaL, saidaA);
    return montarEncoder(saidaL, saidaA, q);
}

// Encoder, áudio e rede: a parte da transmissão que não depende de a imagem
// vir de uma tela, de duas ou da câmera.
//
// Ficava tudo dentro do comecarTransmissao. Separar foi o que permitiu o
// caminho de "só a câmera" existir sem repetir noventa linhas nem encher a
// função de casos especiais.
void Aplicacao::Interno::pararAudioSomente() {
    audio.parar();
    enviandoAudio.store(false);
    if (threadAudio.joinable()) threadAudio.join();
    audioEnc.parar();
    filaAudio.limpar();
}

void Aplicacao::Interno::iniciarAudioSomente() {
    pararAudioSomente();
    erroAudio.clear();
    if (!audioLigado) return;

    uint32_t pidAudioAlvo = 0;
    bool incluirApenasAudio = false;

    if (config.modoWhitelistAudio && !config.appAudioUnico.empty()) {
        const uint32_t candidato = acharRaizParaExcluir({config.appAudioUnico});
        if (candidato != 0 && !ehProcessoGreenLabs(candidato)) {
            pidAudioAlvo = candidato;
            incluirApenasAudio = true;
            info("audio: modo 1 programa ({}) -> pid {}", config.appAudioUnico, pidAudioAlvo);
        } else if (candidato != 0) {
            gl::aviso("audio: bloqueando captura de processo GreenLabs ({}, pid {})",
                      config.appAudioUnico, candidato);
        }
    } else if (telasLigadas.empty() && janelasCapturadas.size() == 1 && !config.modoWhitelistAudio) {
        DWORD winPid = 0;
        ::GetWindowThreadProcessId(janelasCapturadas[0]->janela(), &winPid);
        if (winPid != 0 && !ehProcessoGreenLabs(static_cast<uint32_t>(winPid))) {
            pidAudioAlvo = static_cast<uint32_t>(winPid);
            incluirApenasAudio = true;
            info("audio: modo janela unica -> capturando apenas arvore do pid {}", pidAudioAlvo);
        } else if (winPid != 0) {
            gl::aviso("audio: janela capturada pertence ao GreenLabs (pid {}); nao incluir audio dela",
                      winPid);
        }
    }

    const bool encOk = audioEnc.iniciar();
    if (!encOk) {
        erroAudio = L"Falha ao iniciar áudio";
        erro("audio: falha ao iniciar AudioEncoder");
        return;
    }
    filaAudio.limpar();

    auto consumidorAudio = [this](const float* pcm, uint32_t quadros) {
        const auto t0 = std::chrono::steady_clock::now();

        audioEnc.acumular(pcm, quadros);

        const int64_t agora = std::chrono::duration_cast<std::chrono::microseconds>(
                                  t0.time_since_epoch())
                                  .count();

        for (;;) {
            const auto& pacote = audioEnc.proximo();
            if (pacote.empty()) break;
            filaAudio.enfileirar(pacote.data(), pacote.size(), agora);
        }

        const auto gasto = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
        somaAudioUs.fetch_add(gasto, std::memory_order_relaxed);
        chamadasAudio.fetch_add(1, std::memory_order_relaxed);
        if (gasto > picoAudioUs.load(std::memory_order_relaxed)) {
            picoAudioUs.store(gasto, std::memory_order_relaxed);
        }
    };

    bool capOk = false;
    if (incluirApenasAudio && pidAudioAlvo != 0) {
        capOk = audio.iniciarIncluindo(pidAudioAlvo, std::move(consumidorAudio));
    } else {
        std::vector<std::wstring> excluidosW;
        if (config.excluirApps) {
            excluidosW.reserve(config.appsExcluidos.size());
            for (const auto& app : config.appsExcluidos) {
                if (!app.empty()) excluidosW.push_back(paraW(app));
            }
        }
        // AudioCapture::iniciarExcluindo bloqueia incondicionalmente qualquer processo
        // GreenLabs alem de todos os aplicativos em excluidosW.
        capOk = audio.iniciarExcluindo(excluidosW, std::move(consumidorAudio));
    }

    if (!capOk) {
        erroAudio = paraW(audio.ultimoErro());
        if (erroAudio.empty()) erroAudio = L"Falha na captura de áudio";
        erro("audio: captura falhou ao iniciar: {}", audio.ultimoErro());
    } else {
        enviandoAudio.store(true);
        threadAudio = std::thread([this] { lacoEnvioAudio(); });
    }
}

void Aplicacao::Interno::alternarAudioAoVivo() {
    audioLigado = !audioLigado;
    config.audio = audioLigado;
    config.salvar();
    if (transmitindo) {
        if (audioLigado) iniciarAudioSomente();
        else pararAudioSomente();
    }
    mostrarToast(audioLigado ? L"Som da transmissão ativado" : L"Som da transmissão desativado");
}

bool Aplicacao::Interno::montarEncoder(uint32_t largura, uint32_t altura, const Qualidade& q) {
    ConfigEncoder cfg;
    cfg.largura = largura;
    cfg.altura = altura;
    cfg.fps = q.fps;
    cfg.bitrate = q.bitrate;

    if (!encoder.iniciar(tela.dispositivo(), cfg,
                         [this](const PacoteCodificado& pacote) {
                             enviarQuadroParaTodos(pacote);
                         })) {
        aviso = L"Não foi possível iniciar o encoder de vídeo.";
        return false;
    }
    encoder.pedirQuadroChave();

    iniciarAudioSomente();

    // Quem já está na sala precisa receber a oferta agora; quem chegar depois
    // recebe no aoChegarAlguem.
    std::vector<Participante> agora;
    {
        std::lock_guard trava(travaPares);
        agora = pares;
    }
    for (const auto& p : agora) {
        if (auto conexao = abrirMidiaPara(p.id)) conexao->oferecer();
    }

    transmitindo = true;
    aviso.clear();
    return true;
}

void Aplicacao::Interno::pararTransmissao() {
    // Mesma trava do comecarTransmissao, e pela mesma razão: encoder.parar()
    // enquanto a thread de captura está codificando é destruir o objeto debaixo
    // de quem o usa. A ordem é sempre travaCaptura antes de travaConexoes, aqui
    // e na thread de captura - por isso não há como travar uma na outra.
    std::lock_guard travaTela(travaCaptura);

    if (!transmitindo) return;
    transmitindo = false;
    if (audioLigado && chamadasAudio.load() > 0) {
        info("audio na thread de tempo real: pico {} us, media {} us em {} chamadas",
             picoAudioUs.load(), somaAudioUs.load() / static_cast<int64_t>(chamadasAudio.load()),
             chamadasAudio.load());
    }
    audio.parar();
    enviandoAudio.store(false);
    if (threadAudio.joinable()) threadAudio.join();
    filaAudio.limpar();

    encoder.parar();
    audioEnc.parar();
    fecharJanelasCapturadas();
    // As duas listas TAMBEM: elas guardam shared_ptr das conexoes, entao
    // limpar so o mapa deixava tudo vivo por causa delas - o servidor nunca via
    // a transmissao terminar. Foi efeito do cache que eu criei para tirar o
    // envio de dentro da trava.
    destinosAudio.clear();
    destinosVideo.clear();

    // Avisa que a transmissão acabou, em vez de só parar de mandar pacote.
    //
    // Sem o aviso, quem assiste fica com o último quadro congelado até o
    // próprio tempo sem pacote expirar - e no celular isso demora. O servidor
    // não manda esse recado por conta própria: quem publica é que avisa, e é o
    // que o cliente do navegador já faz.
    //
    // O identificador é o mesmo que o servidor monta para a stream ao
    // encaminhar: "greenlabs-" mais os oito primeiros do dono. É por ele que o
    // outro lado acha o cartão.
    if (!meuId.empty()) {
        Json fim = Json::objeto();
        fim["type"] = Json{std::string("stream-ended")};
        fim["streamId"] = Json{"greenlabs-" + meuId.substr(0, 8)};

        std::vector<std::string> destinos;
        {
            std::lock_guard trava(travaPares);
            for (const auto& p : pares) {
                if (p.id != meuId) destinos.push_back(p.id);
            }
        }
        for (const auto& id : destinos) sinal.enviarPara(id, fim);
    }

    // Em modo retransmissor a conexão com o servidor NÃO cai aqui.
    //
    // Ela é o caminho dos dois sentidos: derrubá-la ao parar de transmitir
    // derruba junto o que se RECEBE, e apertar transmitir de novo não tinha
    // mais por onde sair - dava para ver no diagnóstico "conexao: sem ninguem"
    // com a transmissão ligada. Quem parou fica sem imagem para os outros
    // sozinho, porque o fluxo seca e eles tiram da lista pelo tempo sem pacote.
    //
    // Em malha é diferente: lá a conexão existe por causa da transmissão, e sem
    // ela não há o que manter de pé.
    if (!modoSfu.load()) {
        std::lock_guard trava(travaConexoes);
        conexoes.clear();
    }
}

// Troca a fonte da imagem SEM derrubar a conexão.
//
// Trocar de monitor, de qualidade ou o som ligado/desligado só precisa refazer
// o encoder e o conversor. Antes tudo isso passava por pararTransmissao, que
// também limpa o mapa de conexões - ou seja, mudar de monitor destruía a
// conexão com o servidor e obrigava uma renegociação inteira. Cruzando os dois
// logs dava para ver: "midia com sfu: fechado" no instante da troca, e
// "falhou" um minuto depois, quando a renegociação não completava. O
// travamento que parecia do servidor era isto.
//
// Resolução nova não precisa de renegociação: o H.264 anuncia o tamanho no
// próprio fluxo, pelo SPS, e o decodificador do outro lado se reconfigura
// sozinho. Só é preciso mandar um quadro-chave logo em seguida.
void Aplicacao::Interno::pararEncodeSomente() {
    if (!transmitindo) return;

    // Este bloco vivia, por engano, dentro do callback de tempo real do áudio -
    // dava para ver no commit be30630. Lá ele derrubava a thread de envio e a
    // de decodificação no primeiro pacote depois de conectar, e aqui não havia
    // desmonte nenhum: as threads vazavam a cada transmissão.
    //
    // A captura de som para PRIMEIRO. Enquanto ela roda, o callback continua
    // escrevendo no anel, e parar o consumidor antes do produtor deixaria o
    // anel enchendo sozinho.
    audio.parar();

    enviandoAudio.store(false);
    if (threadAudio.joinable()) threadAudio.join();

    std::lock_guard travaTela(travaCaptura);
    encoder.parar();
    audioEnc.parar();
    fecharJanelasCapturadas();
    filaAudio.limpar();
    transmitindo = false;
}

void Aplicacao::Interno::reiniciarEncode() {
    if (!transmitindo) return;
    pararEncodeSomente();
    comecarTransmissao();
}

// Tela cheia de verdade: a janela cobre o monitor em que ela está.
//
// Não é maximizar. Maximizada, a barra de tarefas continua na frente e a barra
// de título continua ocupando a faixa de cima - e quem pede tela cheia quer a
// imagem, não a moldura. O lugar de antes fica guardado para a volta ser exata,
// inclusive quando a janela estava maximizada.
void Aplicacao::Interno::alternarTelaCheia() {
    if (!telaCheia) {
        ::GetWindowPlacement(janela, &lugarAntes);

        // O monitor de onde a janela está, e não o primário: em duas telas,
        // levar a janela para a outra ao entrar em tela cheia é o tipo de coisa
        // que faz a pessoa achar que o aplicativo travou.
        HMONITOR monitor = ::MonitorFromWindow(janela, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(MONITORINFO)};
        if (!::GetMonitorInfoW(monitor, &info)) return;

        telaCheia = true;
        ::SetWindowPos(janela, HWND_TOP, info.rcMonitor.left, info.rcMonitor.top,
                       info.rcMonitor.right - info.rcMonitor.left,
                       info.rcMonitor.bottom - info.rcMonitor.top,
                       SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        telaCheia = false;
        ::SetWindowPlacement(janela, &lugarAntes);
        ::SetWindowPos(janela, nullptr, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                           SWP_FRAMECHANGED);
    }
}

// Acender ou apagar a câmera.
//
// Ela abre na hora em que é escolhida, e não só quando a transmissão começa: a
// pessoa precisa se ver para saber se está enquadrada, e "clico e não acontece
// nada até eu transmitir" é o mesmo que não ter câmera. Escolher "Desligada"
// fecha o dispositivo de verdade - a luzinha apaga.
// Abre e fecha câmeras até a lista de abertas bater com a escolhida.
//
// A câmera abre na hora em que é MARCADA, e não quando a transmissão começa:
// a pessoa precisa se ver para saber se está enquadrada, e "marco e não
// acontece nada até eu transmitir" é o mesmo que não ter câmera. Desmarcar
// fecha o dispositivo de verdade - a luzinha apaga.
void Aplicacao::Interno::aplicarCameras(const std::vector<std::string>& escolhidas) {
    // Fecha o que saiu da lista.
    for (auto it = camerasAbertas.begin(); it != camerasAbertas.end();) {
        const bool continua =
            std::find(escolhidas.begin(), escolhidas.end(), (*it)->id) != escolhidas.end();
        if (continua) {
            ++it;
            continue;
        }
        (*it)->captura.parar();
        render.esquecerVideo("cam:" + (*it)->id);
        it = camerasAbertas.erase(it);
    }

    // Abre o que entrou, na ordem da escolha - é a mesma ordem em que elas vão
    // aparecer no quadro.
    std::vector<std::string> abertas;
    for (const auto& id : escolhidas) {
        if (auto* ja = cameraAberta(id)) {
            abertas.push_back(ja->id);
            continue;
        }
        auto nova = std::make_unique<CameraAberta>();
        nova->id = id;
        for (const auto& c : cameras) {
            if (c.id == id) nova->nome = c.nome;
        }
        if (!nova->captura.iniciar(id, tela.dispositivo(), tela.contexto())) {
            // Câmera ocupada por outro programa, ou desligada entre a listagem
            // e o clique. Sai da escolha em vez de ficar marcada mostrando nada.
            aviso = L"Não foi possível abrir \"" + paraW(nova->nome) +
                    L"\". Ela pode estar em uso por outro programa.";
            continue;
        }
        abertas.push_back(id);
        camerasAbertas.push_back(std::move(nova));
    }

    // A lista guardada é a das que REALMENTE abriram: deixar na configuração
    // uma câmera que falha toda vez faria o aviso voltar a cada abertura.
    camerasEscolhidas = abertas;
    config.cameras = abertas;
    config.salvar();

    // Só depois: é o conversor do encoder que precisa saber quantas entradas
    // existem agora, e ele só existe transmitindo.
    reiniciarEncode();
}

void Aplicacao::Interno::conectar() {
    const std::string servidor = paraUtf8(campoServidor.valor);
    if (servidor.empty()) {
        aviso = L"Informe o endereço do servidor.";
        return;
    }
    aviso = L"Conectando...";

    config.servidor = servidor;
    config.sala = paraUtf8(campoSala.valor);
    config.nome = paraUtf8(campoNome.valor);
    config.qualidade = qualidadeEscolhida;
    config.audio = audioLigado;
    config.volume = volumeDaChamada;
    config.monitor = monitorEscolhido;
    config.lembrarServidor(servidor, config.sala, config.nome);
    config.salvar();

    // Conexões da sessão anterior não valem nada aqui, e uma delas atrapalha
    // de verdade: o id do servidor é sempre "sfu", então na reconexão a
    // conexão velha - já estável - continuava no mapa. A oferta nova caía nela
    // e era recusada com "Unexpected local description type answer in
    // signaling state stable". Com participante comum isso nunca aparecia,
    // porque o id deles muda a cada entrada.
    {
        std::lock_guard trava(travaConexoes);
        conexoes.clear();
    }

    if (!sinal.entrar(servidor, paraUtf8(campoSala.valor), paraUtf8(campoNome.valor),
                      paraUtf8(campoSenha.valor))) {
        aviso = L"Não foi possível conectar. Confira o endereço e se o servidor está no ar.";
        return;
    }
    aviso.clear();
}

// ---------------------------------------------------------------- midia

std::shared_ptr<ConexaoPar> Aplicacao::Interno::abrirMidiaPara(const std::string& peerId) {
    // Em modo retransmissor existe UMA conexao de midia: a do servidor.
    // Abrir conexao direta com as pessoas fazia a mesma tela chegar duas vezes
    // do outro lado - uma pelo servidor, que funciona, e outra direta, que
    // costuma falhar e fica preta. A guarda fica aqui, no funil por onde toda
    // conexao nasce, e nao em cada chamador: espalhada, sempre escapa uma.
    if (modoSfu.load() && peerId != kIdDoSFU) return nullptr;

    {
        std::lock_guard trava(travaConexoes);
        auto achou = conexoes.find(peerId);
        if (achou != conexoes.end()) return achou->second;
    }

    const Qualidade& q = kQualidades[qualidadeEscolhida];
    ConfigMidia cfg;
    cfg.largura = q.largura;
    cfg.altura = q.altura;
    cfg.fps = q.fps;
    cfg.bitrate = q.bitrate;

    // O servidor em modo SFU tem endereço público: basta o nosso candidato
    // refletido pelo STUN para o caminho fechar. Pedir TURN aqui só adiciona
    // uma espera que já custou a conexão inteira - a coleta demorava 24
    // segundos e o servidor desistia aos 30.
    // TURN ligado tambem contra o servidor. Desliguei achando que so
    // atrasava - e atrasa mesmo a coleta - mas no br-02 o caminho direto nao
    // fecha, e o relay e o unico que funciona: o Electron conecta la porque
    // tem TURN, e o C++ nao conectava porque eu tinha tirado.
    cfg.usarTurn = (peerId != kIdDoSFU);

    auto conexao = std::make_shared<ConexaoPar>(peerId, cfg);

    // O cliente web le "sdp" e o de Electron le "description". Mandar os dois
    // faz o mesmo pacote servir para os dois sem eles precisarem mudar.
    conexao->aoDescrever([this, peerId](const std::string& tipo, const std::string& sdp) {
        Json descricao = Json::objeto();
        descricao["type"] = Json{tipo};
        descricao["sdp"] = Json{sdp};

        Json msg = Json::objeto();
        msg["type"] = Json{tipo};
        msg["sdp"] = descricao;
        msg["description"] = descricao;
        sinal.enviarPara(peerId, msg);
    });

    // Quando o outro lado pede quadro-chave, quem produz é o encoder.
    conexao->aoPedirChave([this] { encoder.pedirQuadroChave(); });

    conexao->aoReceberAudio([this](const std::byte* dados, size_t tamanho,
                                   const std::string& faixaId) {
        if (!dados || tamanho == 0) return;

        // Nunca reproduzir de volta o nosso próprio áudio caso o servidor/SFU
        // reencaminhe nossa faixa local.
        if (faixaId == "greenlabs-tela" || faixaId == "greenlabs-som") return;
        if (!meuId.empty() && meuId.size() >= 8) {
            const std::string meuPrefixo = "greenlabs-" + meuId.substr(0, 8);
            if (faixaId.rfind(meuPrefixo, 0) == 0) return;
        }

        // Se a saída de áudio não estava disponível no arranque (ex.: fone
        // desconectado), tenta recuperar a cada 3 segundos.
        if (!alto.ativo()) {
            const auto agora = std::chrono::steady_clock::now();
            if (agora - ultimaTentativaAlto >= std::chrono::seconds(3)) {
                ultimaTentativaAlto = agora;
                alto.iniciar();
            }
            if (!alto.ativo()) return;
        }

        const std::string chaveDono = chaveDonoDaFaixa(faixaId);
        std::lock_guard t(travaAudioDec);
        if (streamsMutadas.count(chaveDono) > 0) return;
        auto itVol = volumesStreams.find(chaveDono);
        const int volPct = (itVol == volumesStreams.end()) ? 100 : itVol->second;
        if (volPct <= 0) return;

        auto& dec = audioDecodificadores[faixaId];
        if (!dec) {
            dec = std::make_unique<AudioDecoder>();
            if (!dec->iniciar()) {
                dec.reset();
                return;
            }
        }
        const auto& pcm = dec->decodificar(reinterpret_cast<const uint8_t*>(dados), tamanho);
        if (!pcm.empty()) {
            if (volPct < 100) {
                const float ganho = static_cast<float>(volPct) / 100.0f;
                pcmEscalado.resize(pcm.size());
                for (size_t i = 0; i < pcm.size(); ++i) pcmEscalado[i] = pcm[i] * ganho;
                alto.enfileirar(pcmEscalado.data(), static_cast<uint32_t>(pcmEscalado.size() / 2));
            } else {
                alto.enfileirar(pcm.data(), static_cast<uint32_t>(pcm.size() / 2));
            }
        }
    });

    conexao->aoReceberVideo([this, peerId](const std::byte* dados, size_t tamanho,
                                           const std::string& faixaId) {
        if (!decodificando.load()) {
            std::lock_guard trava(travaFilaVideo);
            if (!aceitarVideo) return;
            if (!decodificando.load()) {
                decodificando.store(true);
                threadVideo = std::thread([this] { lacoDecodificacao(); });
            }
        }

        // Uma transmissão por faixa.
        //
        // O faixaId sempre chegou aqui e era jogado fora com um (void). Era por
        // isso que só dava para ver uma pessoa: tudo caía numa fila só e num
        // decodificador só, e duas pessoas transmitindo viravam um fluxo
        // embaralhado. Com uma entrada por faixa, cada uma tem a sua fila, o
        // seu decodificador e a sua imagem.
        std::vector<uint8_t> pacote(reinterpret_cast<const uint8_t*>(dados),
                                    reinterpret_cast<const uint8_t*>(dados) + tamanho);
        {
            std::lock_guard trava(travaTransmissoes);
            auto& espaco = transmissoes[faixaId];
            if (!espaco) {
                espaco = std::make_unique<Transmissao>();
                espaco->id = faixaId;
                info("nova transmissao na sala: faixa {}", faixaId.substr(0, 24));
            }
            auto* t = espaco.get();

            // Em modo retransmissor o peerId é sempre "sfu": as pessoas não
            // falam entre si, então o nome não chega por metadado. Ele sai do
            // próprio identificador da faixa, que o servidor monta como
            // "greenlabs-<8 primeiros do dono>-video".
            //
            // Antes daqui saía "o primeiro participante que não sou eu", o que
            // acerta com duas pessoas na sala e erra com três - e numa chamada
            // de grupo o nome errado embaixo da tela é pior do que nome nenhum.
            if (peerId == kIdDoSFU) {
                std::lock_guard tp(travaPares);
                //
                // Só serve o identificador com a forma que o servidor monta:
                // "greenlabs-" mais oito caracteres do dono. A faixa que NÓS
                // publicamos chega aqui como "greenlabs-tela", que não tem essa
                // forma - e tomá-la por um dono poria o nome de alguém embaixo
                // da nossa própria imagem.
                if (t->dono.empty() && faixaId.rfind("greenlabs-", 0) == 0 &&
                    faixaId.size() >= 18) {
                    const std::string prefixo = faixaId.substr(10, 8);
                    for (const auto& p : pares) {
                        if (p.id != meuId && p.id.rfind(prefixo, 0) == 0) {
                            t->dono = p.id;
                            t->nome = p.nome;
                            break;
                        }
                    }
                }
                if (t->nome.empty()) {
                    for (const auto& p : pares) {
                        if (p.id != meuId) { t->nome = p.nome; break; }
                    }
                    if (t->nome.empty()) t->nome = "Alguem na sala";
                }
            } else if (t->nome.empty()) {
                t->dono = peerId;
                t->nome = peerId;
            }
            t->visto = std::chrono::steady_clock::now();

            std::lock_guard tf(t->travaFila);
            // H.264 não admite descarte no meio. Cada quadro P só faz sentido
            // a partir do anterior, então jogar fora o mais antigo corrompe
            // tudo até o próximo keyframe - e é exatamente isso que se via
            // como a tela congelando.
            //
            // Se a fila enche, o decodificador parou de valer: limpa tudo de
            // uma vez e espera o próximo keyframe - um corte só, em vez de
            // corrupção contínua.
            if (t->fila.size() >= 30) {
                t->fila.clear();
                videoDescartes.fetch_add(1, std::memory_order_relaxed);
            }
            videoChegou.fetch_add(1, std::memory_order_relaxed);
            if (t->fila.size() > videoPicoFila.load(std::memory_order_relaxed)) {
                videoPicoFila.store(t->fila.size(), std::memory_order_relaxed);
            }
            t->fila.push_back(std::move(pacote));
        }
        {
            std::lock_guard trava(travaFilaVideo);
            videoPendente = true;
        }
        temVideo.notify_one();
    });

    conexao->aoCandidato([this, peerId](const std::string& candidato, const std::string& mid) {
        Json corpo = Json::objeto();
        corpo["candidate"] = Json{candidato};
        corpo["sdpMid"] = Json{mid};
        corpo["sdpMLineIndex"] = Json{0};

        Json msg = Json::objeto();
        msg["type"] = Json{"ice"};
        msg["candidate"] = corpo;
        sinal.enviarPara(peerId, msg);
    });

    // A faixa NÃO é criada aqui de propósito. Quando somos nós que
    // respondemos, ela nasce da oferta do outro lado (pelo onTrack) e já vem
    // com o mid certo. Criar uma nossa antes fazia o onTrack ser ignorado, e a
    // faixa com mid proprio nao casava com nenhuma m-line da oferta: a conexao
    // ficava de pe e nenhum quadro saia.
    {
        std::lock_guard trava(travaConexoes);
        conexoes[peerId] = conexao;
    }
    return conexao;
}

void Aplicacao::Interno::tratarRepasse(const std::string& de, const Json& msg) {
    const std::string tipo = msg.texto("type");

    std::shared_ptr<ConexaoPar> conexao;
    {
        std::lock_guard trava(travaConexoes);
        auto achou = conexoes.find(de);
        if (achou != conexoes.end()) conexao = achou->second;
    }

    // Colisão: os dois lados ofereceram ao mesmo tempo. Aplicar a oferta do
    // outro por cima da nossa dá "Incompatible roles" e a conexão morre ali.
    //
    // A regra é a mesma dos outros clientes: quem tem o id maior cede. Como o
    // libdatachannel não desfaz uma descrição local, ceder significa recriar a
    // conexão do zero - e é o que acontece aqui.
    if (conexao && tipo == "offer" && conexao->ofertaPendente()) {
        // Contra o servidor não há desempate: ele é quem renegocia para a sala
        // inteira, e uma oferta nossa que vença a dele deixa a mídia sem sair
        // do lugar. O desempate por id ainda por cima favorecia o lado errado
        // - "sfu" é maior que qualquer UUID em ordem de texto, então nós
        // sempre mantínhamos a nossa e ignorávamos a dele.
        if (de == kIdDoSFU || de < meuId) {
            gl::aviso("colisao de ofertas com {}: cedendo", de.substr(0, 8));
            {
                std::lock_guard trava(travaConexoes);
                conexoes.erase(de);
            }
            conexao = abrirMidiaPara(de);
        } else {
            gl::aviso("colisao de ofertas com {}: mantendo a nossa", de.substr(0, 8));
            return;
        }
    }

    // Oferta de alguém com quem ainda não há conexão: cria e responde.
    //
    // Sem isto o cliente só sabia falar, nunca ouvir - e quando o outro lado
    // oferecia primeiro (o que acontece quando ele entra na sala depois de
    // nós), a oferta era jogada fora em silêncio. Ele ficava esperando resposta
    // que nunca vinha, e quando nós ofereciamos depois ele ignorava por
    // colisão. Nenhum dos dois conectava, e o resultado era tela preta com
    // "transmitindo" na interface.
    if (!conexao && tipo == "offer") {
        conexao = abrirMidiaPara(de);
    }
    if (!conexao) return;

    if (tipo == "answer" || tipo == "offer") {
        // De novo os dois nomes de campo, porque os dois clientes usam nomes
        // diferentes para a mesma coisa.
        const Json& corpo = msg.tem("sdp") ? msg.filho("sdp") : msg.filho("description");
        const std::string sdp = corpo.ehObjeto() ? corpo.texto("sdp") : msg.texto("sdp");
        if (!sdp.empty()) conexao->receberDescricao(tipo, sdp);
        return;
    }

    if (tipo == "ice") {
        const Json& corpo = msg.filho("candidate");
        const std::string candidato =
            corpo.ehObjeto() ? corpo.texto("candidate") : msg.texto("candidate");
        const std::string mid = corpo.ehObjeto() ? corpo.texto("sdpMid", "0") : "0";
        if (!candidato.empty()) conexao->receberCandidato(candidato, mid);
    }
}

// exibirQuadroRecebido converte o quadro decodado e guarda para o desenho.
//
// Chamado da thread da rede, e o desenho acontece na thread da janela - por
// isso a trava. Guarda só o ponteiro: a textura pertence ao conversor e vale
// até o próximo quadro, que é o comportamento que a interface quer de qualquer
// forma (ela desenha o mais recente).
void Aplicacao::Interno::exibirQuadroDe(Transmissao& quem, ID3D11Texture2D* nv12,
                                        uint32_t largura, uint32_t altura) {
    if (!nv12 || largura == 0 || altura == 0) return;

    // Passa para o próximo do rodízio antes de escrever: assim o Video
    // Processor nunca escreve na textura que a interface está desenhando.
    quem.exibicaoAtual = (quem.exibicaoAtual + 1) % Transmissao::kBuffers;
    ColorConverter& conversor = quem.exibicao[quem.exibicaoAtual];
    bool& pronto = quem.exibicaoPronta[quem.exibicaoAtual];

    if (!pronto || conversor.largura() != largura || conversor.altura() != altura) {
        if (!conversor.iniciar(tela.dispositivo(), tela.contexto(), largura, altura, largura,
                               altura, ColorConverter::Saida::Bgra)) {
            return;
        }
        pronto = true;
        if (quem.exibicaoAtual == 0) {
            info("recebendo video de {}: {}x{}", quem.nome, largura, altura);
        }
    }

    ID3D11Texture2D* bgra = conversor.converter(nv12);
    if (!bgra) return;

    std::lock_guard trava(quem.travaQuadro);
    quem.quadro = bgra;
    quem.largura = largura;
    quem.altura = altura;
}

// Uma thread só, servindo todas as transmissões por vez.
//
// Uma thread por transmissão seria o desenho óbvio, e é o errado aqui: todas
// usariam o mesmo dispositivo D3D11, e já custou caro descobrir que sequências
// D3D de threads diferentes se intercalam e penduram a GPU. Com uma thread só,
// a concorrência sobre o dispositivo continua sendo a mesma de sempre - esta
// thread e a da interface - por mais gente que entre na sala.
void Aplicacao::Interno::lacoDecodificacao() {
    std::vector<uint8_t> quadro;
    std::vector<Transmissao*> lista;

    bool restante = false;
    while (decodificando.load()) {
        {
            std::unique_lock t(travaFilaVideo);
            if (!restante) {
                // Mesmo sem quadros, verificar se alguma transmissão expirou.
                temVideo.wait_for(t, std::chrono::milliseconds(250),
                                  [this] { return videoPendente || !decodificando.load(); });
            }
            videoPendente = false;
        }
        restante = false;
        if (!decodificando.load()) break;

        lista.clear();
        {
            std::lock_guard t(travaTransmissoes);
            for (auto& [id, quem] : transmissoes) lista.push_back(quem.get());
        }

        for (Transmissao* quem : lista) {
            // O decodificador nasce na primeira vez que esta transmissão tem
            // quadro. Criar antes gastaria GPU por alguém que talvez nunca
            // transmita.
            if (!quem->decodificadorPronto) {
                if (!quem->decodificador.iniciar(
                        tela.dispositivo(),
                        [this, quem](ID3D11Texture2D* nv12, uint32_t l, uint32_t a) {
                            exibirQuadroDe(*quem, nv12, l, a);
                        })) {
                    continue;
                }
                quem->decodificadorPronto = true;
            }

            // No máximo alguns quadros por volta, para uma transmissão atrasada
            // não deixar as outras paradas.
            const size_t lote = std::max<size_t>(1, 4 / lista.size());
            for (size_t i = 0; i < lote; ++i) {
                {
                    std::lock_guard tf(quem->travaFila);
                    if (quem->fila.empty()) break;
                    quadro.swap(quem->fila.front());
                    quem->fila.pop_front();
                    if (i + 1 == lote && !quem->fila.empty()) restante = true;
                }

                const auto antes = std::chrono::steady_clock::now();
                quem->decodificador.decodificar(
                    quadro.data(), quadro.size(),
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        antes.time_since_epoch())
                        .count());
                const auto gasto = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - antes)
                                       .count();
                videoDecodado.fetch_add(1, std::memory_order_relaxed);
                videoDecodeUsSoma.fetch_add(static_cast<uint64_t>(gasto),
                                            std::memory_order_relaxed);
                if (static_cast<uint64_t>(gasto) >
                    videoDecodeUsPico.load(std::memory_order_relaxed)) {
                    videoDecodeUsPico.store(static_cast<uint64_t>(gasto),
                                            std::memory_order_relaxed);
                }
            }
        }

        // Quem parou de mandar sai da lista. O servidor não avisa fim de faixa;
        // o fluxo simplesmente seca, e sem isto o cartão ficaria para sempre na
        // tela mostrando o último quadro de alguém que já saiu.
        const auto agora = std::chrono::steady_clock::now();
        std::lock_guard t(travaTransmissoes);
        for (auto it = transmissoes.begin(); it != transmissoes.end();) {
            if (it->second && agora - it->second->visto > std::chrono::seconds(5)) {
                info("transmissao encerrada: {}", it->second->nome);
                render.esquecerVideo(it->first);
                if (noPalco == it->first) noPalco.clear();
                it = transmissoes.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void Aplicacao::Interno::lacoEnvioAudio() {
    FilaAudio::Pacote pacote;

    while (enviandoAudio.load()) {
        if (!filaAudio.retirar(pacote)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        {
            std::lock_guard trava(travaConexoes);
            destinosAudio.clear();
            destinosAudio.reserve(conexoes.size());
            for (auto& [id, conexao] : conexoes) {
                if (conexao) destinosAudio.push_back(conexao);
            }
        }
        for (auto& conexao : destinosAudio) {
            conexao->enviarAudio(pacote.dados.data(), pacote.tamanho, pacote.tempoUs);
        }
    }
}

void Aplicacao::Interno::enviarQuadroParaTodos(const PacoteCodificado& pacote) {
    // Um encoder, N transportes. Codificar por destinatario multiplicaria o
    // custo pelo tamanho da sala e derrubaria a maquina numa chamada grande.
    // Envio FORA da trava, pelo mesmo motivo do audio: segurar travaConexoes
    // durante o envio poe as duas midias uma na frente da outra.
    {
        std::lock_guard trava(travaConexoes);
        destinosVideo.clear();
        destinosVideo.reserve(conexoes.size());
        for (auto& [id, conexao] : conexoes) {
            if (conexao && conexao->pronto()) destinosVideo.push_back(conexao);
        }
    }
    const bool varios = destinosVideo.size() >= 3 && kQualidades[qualidadeEscolhida].fps >= 60;
    for (auto& conexao : destinosVideo) {
        conexao->enviarVideo(pacote.dados, pacote.tamanho, pacote.tempoUs, pacote.chave, varios);
    }
}

// ---------------------------------------------------------------- entrada

Campo* Aplicacao::Interno::campoFocado() {
    if (campoNome.focado) return &campoNome;
    if (campoServidor.focado) return &campoServidor;
    if (campoSala.focado) return &campoSala;
    if (campoSenha.focado) return &campoSenha;
    if (campoNovoApp.focado) return &campoNovoApp;
    if (campoNovoServidor.focado) return &campoNovoServidor;
    if (campoNovaSala.focado) return &campoNovaSala;
    if (campoNovoApelido.focado) return &campoNovoApelido;
    if (campoPortaHospedar.focado) return &campoPortaHospedar;
    return nullptr;
}

// Ctrl+V. O WM_CHAR entrega 0x16 para essa combinação, e sem tratar isso
// simplesmente não dava para colar o endereço do servidor - que é justamente o
// texto que ninguém quer digitar na mão.
void Aplicacao::Interno::colar() {
    Campo* campo = campoFocado();
    if (!campo || !::OpenClipboard(janela)) return;

    if (campo->tudoSelecionado) {
        campo->valor.clear();
        campo->tudoSelecionado = false;
    }

    if (HANDLE dados = ::GetClipboardData(CF_UNICODETEXT)) {
        if (auto* texto = static_cast<const wchar_t*>(::GlobalLock(dados))) {
            for (const wchar_t* p = texto; *p && campo->valor.size() < 200; ++p) {
                // Endereço copiado de um chat costuma vir com quebra de linha
                // grudada; deixá-la entrar quebraria a conexão sem explicação.
                if (*p >= 32) campo->valor.push_back(*p);
            }
            ::GlobalUnlock(dados);
        }
    }
    ::CloseClipboard();
}

void Aplicacao::Interno::tecla(wchar_t c) {
    if (c == 0x16) {  // Ctrl+V
        colar();
        return;
    }
    if (c == 0x01) {  // Ctrl+A
        if (Campo* campo = campoFocado()) campo->tudoSelecionado = !campo->valor.empty();
        return;
    }
    Campo* campo = campoFocado();
    if (!campo) return;

    // Com tudo marcado, qualquer tecla que produza texto substitui o conteúdo -
    // e Backspace apaga tudo de uma vez. É o comportamento que a pessoa espera
    // depois de um Ctrl+A.
    if (campo->tudoSelecionado && (c == L'\b' || c >= 32)) {
        campo->valor.clear();
        campo->tudoSelecionado = false;
        if (c == L'\b') return;
    }

    if (c == L'\b') {
        if (!campo->valor.empty()) campo->valor.pop_back();
    } else if (c == L'\t' || c == L'\r') {
        // Enter na tela de entrada vale como clicar em entrar.
        if (telaAtual == Tela::Entrada && c == L'\r') conectar();
    } else if (c >= 32) {
        if (campo->valor.size() < 120) campo->valor.push_back(c);
    }
}

// Troca o monitor PRINCIPAL: o que define de qual placa vem o dispositivo D3D.
//
// É a operação cara. Todo o resto - encoder, decodificador, interface, câmera -
// vive nesse dispositivo, e trocá-lo significa refazer tudo. Por isso ligar uma
// segunda tela não passa por aqui: a extra entra por iniciarCom, no dispositivo
// que já existe.
void Aplicacao::Interno::trocarPrincipal(int novo) {
    const bool estavaTransmitindo = transmitindo;
    // So o encode: a conexao com o servidor continua de pe. Antes
    // isto chamava pararTransmissao, que limpa o mapa de conexoes -
    // trocar de monitor derrubava a chamada inteira e a
    // renegociacao seguinte falhava.
    pararEncodeSomente();
    fecharJanelasCapturadas();
    soltarCamerasDoDispositivo();

    // O renderizador vive no dispositivo D3D11 da captura. Trocar de
    // monitor destrói esse dispositivo, então ele precisa soltar
    // tudo ANTES - senão fica com uma cadeia de troca apontando para
    // um dispositivo morto, e a nova criação falha em silêncio
    // porque o DXGI só aceita uma cadeia por janela.
    render.liberar();
    cursorPronto = false;

    monitorEscolhido = novo;
    // Trocar o monitor troca o objeto de duplicação por baixo da
    // thread de captura. Sem esta trava ela estaria adquirindo
    // quadro de um objeto que deixou de existir no meio da chamada.
    {
        std::lock_guard travaTela(travaCaptura);
        if (quadroAtual) {
            tela.liberarQuadro();
            quadroAtual = nullptr;
        }
        ultimoQuadroTela.Reset();
        {
            std::lock_guard t(travaPrevia);
            quadroPrevia = nullptr;
        }
        for (auto& t : previaTex) t.Reset();
        previaLargura = 0;
        previaAltura = 0;
        cursorPronto = false;

        // O decodificador também: ele nasceu amarrado ao dispositivo
        // D3D antigo, e trocar de monitor cria um novo. Sem derrubar
        // aqui, ele seguia decodificando para uma GPU que não é mais
        // a nossa - e a tela de quem estava transmitindo
        // simplesmente não aparecia mais depois da troca.
        pararDecodificacao();
        decodificador.parar();
        {
            std::lock_guard t(travaTransmissoes);
            transmissoes.clear();
            noPalco.clear();
        }

        if (!tela.iniciar(static_cast<uint32_t>(novo))) {
            aviso = L"Não foi possível capturar esse monitor.";
            tela.iniciar(0);
            monitorEscolhido = 0;
        }
    }
    if (!render.iniciar(janela, tela.dispositivo())) {
        aviso = L"A troca de monitor falhou. Reabra o aplicativo.";
        return;
    }
    {
        std::lock_guard trava(travaFilaVideo);
        aceitarVideo = true;
    }
    reabrirCameras();
    if (estavaTransmitindo) comecarTransmissao();
}

void Aplicacao::Interno::clique(float x, float y) {
    // O modal come todos os cliques enquanto está aberto. É o que faz dele um
    // modal: nada atrás dele responde.
    if (modal == Modal::Config) {
        if (dentro(btModalFechar, x, y) || dentro(btConfigConcluir, x, y)) {
            // Concluir é fechar salvando: o que está nos campos vira o que
            // vale. Dois botões que fazem quase a mesma coisa confundiriam.
            config.nome = paraUtf8(campoNome.valor);
            config.servidor = paraUtf8(campoServidor.valor);
            config.sala = paraUtf8(campoSala.valor);
            config.salvar();
            fecharModal();
            return;
        }
        for (size_t i = 0; i < btAbasConfig.size(); ++i) {
            if (dentro(btAbasConfig[i], x, y)) {
                abaConfig = static_cast<int>(i);
                rolagemConfig = 0;
                avisoConfig.clear();
                if (abaConfig == 1) appsRodando = listarAppsEmExecucao();
                if (abaConfig == 3) hospedeiro.atualizarDisponibilidade();
                return;
            }
        }
        if (abaConfig == 0) {
            for (Campo* campo : {&campoNome, &campoServidor, &campoSala}) {
                campo->focado = dentro(campo->area, x, y);
                if (!campo->focado) campo->tudoSelecionado = false;
            }
            campoNovoApp.focado = false;
            campoNovoServidor.focado = campoNovaSala.focado = campoNovoApelido.focado = false;
            campoPortaHospedar.focado = false;
            if (dentro(btSalvarPadrao, x, y)) {
                config.nome = paraUtf8(campoNome.valor);
                config.servidor = paraUtf8(campoServidor.valor);
                config.sala = paraUtf8(campoSala.valor);
                config.lembrarServidor(config.servidor, config.sala, config.nome);
                config.salvar();
                avisoConfig = L"Salvo. É o que vai abrir da próxima vez.";
                return;
            }
            if (dentro(btRestaurar, x, y)) {
                const Config limpo;
                config.qualidade = limpo.qualidade;
                config.audio = limpo.audio;
                config.excluirApps = limpo.excluirApps;
                config.modoWhitelistAudio = limpo.modoWhitelistAudio;
                config.appAudioUnico.clear();
                config.appsExcluidos = limpo.appsExcluidos;
                config.volume = limpo.volume;
                config.telas = {0};
                config.cameras.clear();
                config.salvar();

                qualidadeEscolhida = config.qualidade;
                audioLigado = config.audio;
                volumeDaChamada = config.volume;
                alto.definirVolume(static_cast<float>(volumeDaChamada) / 100.0f);
                telasLigadas = config.telas;
                janelasLigadas.clear();
                aplicarCameras({});
                avisoConfig = L"Preferências restauradas.";
                return;
            }
            return;
        }
        if (abaConfig == 1) {
            campoNovoApp.focado = dentro(campoNovoApp.area, x, y);
            if (!campoNovoApp.focado) campoNovoApp.tudoSelecionado = false;
            campoNome.focado = campoServidor.focado = campoSala.focado = false;
            campoNovoServidor.focado = campoNovaSala.focado = campoNovoApelido.focado = false;
            campoPortaHospedar.focado = false;

            if (dentro(btModoBlacklist, x, y)) {
                audioLigado = true;
                config.audio = true;
                config.excluirApps = true;
                config.modoWhitelistAudio = false;
                config.salvar();
                if (transmitindo) iniciarAudioSomente();
                avisoConfig = L"Som configurado: tudo, menos o Discord.";
                return;
            }
            if (dentro(btModoWhitelist, x, y)) {
                audioLigado = true;
                config.audio = true;
                config.excluirApps = true;
                config.modoWhitelistAudio = true;
                if (config.appAudioUnico.empty() && !appsRodando.empty()) {
                    config.appAudioUnico = appsRodando[0];
                }
                config.salvar();
                if (transmitindo) iniciarAudioSomente();
                avisoConfig = L"Escolha abaixo o programa que quer transmitir o som.";
                return;
            }
            if (dentro(btModoSemSom, x, y)) {
                audioLigado = false;
                config.audio = false;
                config.salvar();
                if (transmitindo) pararAudioSomente();
                avisoConfig = L"Som da transmissão desligado.";
                return;
            }
            if (dentro(btAtualizarApps, x, y)) {
                appsRodando = listarAppsEmExecucao();
                avisoConfig = L"Lista de programas atualizada.";
                return;
            }
            for (size_t i = 0; i < btAppsRodando.size() && i < appsRodando.size(); ++i) {
                if (dentro(btAppsRodando[i], x, y)) {
                    const std::string& app = appsRodando[i];
                    if (config.modoWhitelistAudio) {
                        config.appAudioUnico = app;
                        audioLigado = true;
                        config.audio = true;
                        config.salvar();
                        if (transmitindo) iniciarAudioSomente();
                        avisoConfig = L"Som: só " + nomeAmigavelApp(app);
                    } else {
                        auto it = std::find(config.appsExcluidos.begin(), config.appsExcluidos.end(), app);
                        if (it != config.appsExcluidos.end()) {
                            config.appsExcluidos.erase(it);
                            avisoConfig = L"Removido: " + nomeAmigavelApp(app);
                        } else {
                            config.appsExcluidos.push_back(app);
                            avisoConfig = L"Não entra no som: " + nomeAmigavelApp(app);
                        }
                        config.salvar();
                        if (transmitindo && audioLigado) iniciarAudioSomente();
                    }
                    return;
                }
            }
            if (dentro(btAdicionarApp, x, y)) {
                std::string novo = paraUtf8(campoNovoApp.valor);
                std::string limpo;
                for (char ch : novo) {
                    if (ch != ' ' && ch != '\t') {
                        limpo.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                    }
                }
                if (limpo.size() > 4 && limpo.compare(limpo.size() - 4, 4, ".exe") == 0) {
                    limpo.resize(limpo.size() - 4);
                }
                if (!limpo.empty()) {
                    if (config.modoWhitelistAudio) {
                        config.appAudioUnico = limpo;
                        audioLigado = true;
                        config.audio = true;
                        config.salvar();
                        if (transmitindo) iniciarAudioSomente();
                        avisoConfig = L"Som: só " + nomeAmigavelApp(limpo);
                    } else if (std::find(config.appsExcluidos.begin(), config.appsExcluidos.end(), limpo) ==
                               config.appsExcluidos.end()) {
                        config.appsExcluidos.push_back(limpo);
                        config.salvar();
                        if (transmitindo && audioLigado) iniciarAudioSomente();
                        avisoConfig = L"Adicionado: " + nomeAmigavelApp(limpo);
                    }
                    campoNovoApp.valor.clear();
                }
                return;
            }
            if (dentro(btRestaurarApps, x, y)) {
                const Config padrao;
                audioLigado = true;
                config.audio = true;
                config.excluirApps = true;
                config.modoWhitelistAudio = false;
                config.appAudioUnico.clear();
                config.appsExcluidos = padrao.appsExcluidos;
                config.salvar();
                if (transmitindo) iniciarAudioSomente();
                avisoConfig = L"Restaurado para o padrão (tudo, menos Discord).";
                return;
            }
            for (size_t i = 0; i < btRemoverAppExcluido.size() && i < config.appsExcluidos.size(); ++i) {
                if (dentro(btRemoverAppExcluido[i], x, y)) {
                    config.appsExcluidos.erase(config.appsExcluidos.begin() + static_cast<long>(i));
                    config.salvar();
                    if (transmitindo && audioLigado && !config.modoWhitelistAudio) iniciarAudioSomente();
                    return;
                }
            }
            return;
        }
        if (abaConfig == 3) {
            // Aba Hospedar (servidor local + túnel público)
            campoNome.focado = campoServidor.focado = campoSala.focado = campoNovoApp.focado = false;
            campoNovoServidor.focado = campoNovaSala.focado = campoNovoApelido.focado = false;
            campoPortaHospedar.focado = dentro(campoPortaHospedar.area, x, y);
            if (!campoPortaHospedar.focado) campoPortaHospedar.tudoSelecionado = false;

            const auto est = hospedeiro.estado();
            if (dentro(btHospedarTunel, x, y)) {
                hospedarTunel = !hospedarTunel;
                return;
            }
            if (dentro(btHospedarBaixarTunel, x, y) && !est.baixandoTunel) {
                hospedeiro.baixarCloudflaredAsync();
                avisoConfig = L"Baixando túnel público em segundo plano...";
                return;
            }
            if (dentro(btHospedarIniciar, x, y)) {
                if (est.servidorRodando) {
                    hospedeiro.parar();
                    avisoConfig = L"Servidor local parado.";
                } else {
                    int porta = 25640;
                    try { porta = std::stoi(paraUtf8(campoPortaHospedar.valor)); } catch (...) {}
                    if (porta < 1024 || porta > 65535) porta = 25640;
                    if (hospedeiro.iniciar(porta, true, hospedarTunel)) {
                        avisoConfig = hospedarTunel
                            ? L"Servidor iniciado! Aguardando link público..."
                            : L"Servidor local iniciado!";
                    } else {
                        avisoConfig = paraW(hospedeiro.estado().erro);
                    }
                }
                return;
            }
            auto usarEnderecoHospedado = [&](const std::string& end) {
                if (end.empty()) return;
                campoServidor.valor = paraW(end);
                config.servidor = end;
                config.lembrarServidor(end, config.sala, config.nome);
                config.salvar();
                fecharModal();
                conectar();
            };
            if (!est.linkPublico.empty() && dentro(btCopiarLinkPub, x, y)) {
                copiarTexto(paraW(est.linkPublico), L"Link público copiado!");
                return;
            }
            if (!est.linkPublico.empty() && dentro(btUsarLinkPub, x, y)) {
                usarEnderecoHospedado(est.linkPublico);
                return;
            }
            if (!est.ipLocal.empty() && dentro(btCopiarIpLocal, x, y)) {
                copiarTexto(paraW(est.ipLocal), L"Endereço local copiado!");
                return;
            }
            if (!est.ipLocal.empty() && dentro(btUsarIpLocal, x, y)) {
                usarEnderecoHospedado(est.ipLocal);
                return;
            }
            if (!est.ipVpn.empty() && dentro(btCopiarIpVpn, x, y)) {
                copiarTexto(paraW(est.ipVpn), L"Endereço VPN copiado!");
                return;
            }
            if (!est.ipVpn.empty() && dentro(btUsarIpVpn, x, y)) {
                usarEnderecoHospedado(est.ipVpn);
                return;
            }
            return;
        }
        if (abaConfig == 4) {
            if (dentro(btLimparLog, x, y)) {
                avisoConfig = limparLog() ? L"Logs apagados." : L"Não foi possível limpar o log.";
            }
            return;
        }
        // abaConfig == 2 (Servidores)
        campoNome.focado = campoServidor.focado = campoSala.focado = campoNovoApp.focado = false;
        campoPortaHospedar.focado = false;
        for (Campo* campo : {&campoNovoServidor, &campoNovaSala, &campoNovoApelido}) {
            campo->focado = dentro(campo->area, x, y);
            if (!campo->focado) campo->tudoSelecionado = false;
        }
        if (dentro(btAdicionarServidor, x, y)) {
            const std::string end = paraUtf8(campoNovoServidor.valor);
            if (!end.empty()) {
                const std::string salaNova = campoNovaSala.valor.empty() ? "call1" : paraUtf8(campoNovaSala.valor);
                const std::string apelidoNovo = paraUtf8(campoNovoApelido.valor);
                config.lembrarServidor(end, salaNova, apelidoNovo);
                config.salvar();
                campoNovoServidor.valor.clear();
                campoNovaSala.valor = L"call1";
                campoNovoApelido.valor.clear();
                avisoConfig = L"Servidor adicionado.";
            }
            return;
        }
        for (size_t i = 0; i < btFavoritarServidor.size() && i < config.servidoresSalvos.size(); ++i) {
            if (dentro(btFavoritarServidor[i], x, y)) {
                config.definirServidorPadrao(i);
                config.salvar();
                if (config.servidoresSalvos[i].padrao) {
                    campoServidor.valor = paraW(config.servidoresSalvos[i].endereco);
                    campoSala.valor = paraW(config.servidoresSalvos[i].sala);
                    if (!config.servidoresSalvos[i].apelido.empty()) {
                        campoNome.valor = paraW(config.servidoresSalvos[i].apelido);
                    }
                    avisoConfig = L"Definido como servidor padrão.";
                }
                return;
            }
        }
        for (size_t i = 0; i < btRemoverServidor.size() && i < config.servidoresSalvos.size(); ++i) {
            if (dentro(btRemoverServidor[i], x, y)) {
                const std::string remEnd = config.servidoresSalvos[i].endereco;
                config.servidoresSalvos.erase(config.servidoresSalvos.begin() + static_cast<long>(i));
                std::erase(config.servidores, remEnd);
                config.salvar();
                return;
            }
        }
        for (size_t i = 0; i < btServidoresConfig.size() && i < config.servidoresSalvos.size(); ++i) {
            if (dentro(btServidoresConfig[i], x, y)) {
                const auto& s = config.servidoresSalvos[i];
                campoServidor.valor = paraW(s.endereco);
                campoSala.valor = paraW(s.sala);
                if (!s.apelido.empty()) campoNome.valor = paraW(s.apelido);
                config.servidor = s.endereco;
                config.sala = s.sala;
                if (!s.apelido.empty()) config.nome = s.apelido;
                config.salvar();
                abaConfig = 0;
                rolagemConfig = 0;
                return;
            }
        }
        return;
    }

    if (modal == Modal::Fonte) {
        if (dentro(btModalFechar, x, y)) { fecharModal(); return; }
        if (dentro(btAbaTelas, x, y)) { abaModal = 0; rolagemModal = 0; return; }
        if (dentro(btAbaJanelas, x, y)) {
            abaModal = 1;
            rolagemModal = 0;
            janelasDisponiveis = WindowCapture::listar(janela);
            previasJanelasModal.clear();
            previasJanelasModal.resize(janelasDisponiveis.size());
            ultimaPreviaJanela = {};
            return;
        }
        if (!cameras.empty() && dentro(btAbaCameras, x, y)) { abaModal = 2; rolagemModal = 0; return; }
        for (int m = 0; m < 3; ++m) {
            if (dentro(btModalModoAudio[m], x, y)) {
                modoAudioNoModal = m;
                if (m == 1) {
                    appsRodando = listarAppsEmExecucao();
                    if (appAudioNoModal.empty() && !appsRodando.empty()) {
                        appAudioNoModal = appsRodando[0];
                    }
                }
                return;
            }
        }
        if (modoAudioNoModal == 1) {
            for (size_t i = 0; i < btModalAppsAudio.size() && i < appsRodando.size(); ++i) {
                if (dentro(btModalAppsAudio[i], x, y)) {
                    appAudioNoModal = appsRodando[i];
                    return;
                }
            }
        }

        for (size_t i = 0; i < btQualidades.size(); ++i) {
            if (dentro(btQualidades[i], x, y)) {
                qualidadeNoModal = static_cast<int>(i);
                return;
            }
        }

        for (size_t i = 0; i < btCartoesModal.size(); ++i) {
            if (!dentro(btCartoesModal[i], x, y)) continue;
            if (abaModal == 0) {
                const int indice = static_cast<int>(i);
                const auto achou = std::find(telasNoModal.begin(), telasNoModal.end(), indice);
                if (achou != telasNoModal.end()) telasNoModal.erase(achou);
                else telasNoModal.push_back(indice);
            } else if (abaModal == 1 && i < janelasDisponiveis.size()) {
                HWND h = janelasDisponiveis[i].hwnd;
                const auto achou = std::find(janelasNoModal.begin(), janelasNoModal.end(), h);
                if (achou != janelasNoModal.end()) janelasNoModal.erase(achou);
                else janelasNoModal.push_back(h);
            } else if (abaModal == 2 && i < cameras.size()) {
                const std::string& id = cameras[i].id;
                const auto achou = std::find(camerasNoModal.begin(), camerasNoModal.end(), id);
                if (achou != camerasNoModal.end()) {
                    camerasNoModal.erase(achou);
                } else {
                    camerasNoModal.push_back(id);
                }
                aplicarCameras(camerasNoModal);
                camerasNoModal = camerasEscolhidas;
            }
            return;
        }

        if (dentro(btModalConfirmar, x, y) &&
            !(telasNoModal.empty() && janelasNoModal.empty() && camerasNoModal.empty())) {
            confirmarModal();
        }
        return;
    }

    if (dentro(btFechar, x, y)) {
        ::PostMessageW(janela, WM_CLOSE, 0, 0);
        return;
    }
    if (dentro(btMinimizar, x, y)) {
        ::ShowWindow(janela, SW_MINIMIZE);
        return;
    }

    // A engrenagem fica na BARRA, fora da area rolavel do painel - e mais
    // abaixo ha um return antecipado para tudo que esta fora dela. Testar aqui,
    // junto dos outros botoes da barra, e o que faz o clique chegar: antes ele
    // era engolido por aquele return e a engrenagem simplesmente nao respondia.
    // A barra de ações e o palco ficam FORA da área rolável do painel, e mais
    // abaixo há um return antecipado para tudo que está fora dela. Testar aqui,
    // junto dos botões da janela, é o que faz esses cliques chegarem - foi
    // exatamente por estar depois daquele return que a engrenagem não respondia.
    if (dentro(btEngrenagem, x, y)) {
        abrirConfig();
        return;
    }
    if (dentro(btBarraAudio, x, y)) {
        alternarAudioAoVivo();
        return;
    }
    if (dentro(btBarraLink, x, y)) {
        copiarLinkConvite();
        return;
    }
    if (dentro(btBarraFonte, x, y)) {
        abrirModal();
        return;
    }
    if (!cameras.empty() && dentro(btBarraCamera, x, y)) {
        abrirModal();
        abaModal = 2;
        return;
    }
    if (dentro(btBarraTransmitir, x, y)) {
        // Parar e imediato; comecar passa pela escolha do que vai no ar.
        if (transmitindo) pararTransmissao();
        else abrirModal();
        return;
    }
    if (dentro(btBarraSair, x, y)) {
        if (conectado.load()) {
            pararTransmissao();
            sinal.sair();
            conectado.store(false);
            telaAtual = Tela::Entrada;
        } else {
            conectar();
        }
        return;
    }
    for (size_t i = 0; i < btDivisoes.size(); ++i) {
        if (!dentro(btDivisoes[i], x, y)) continue;
        divisoes = (i == 0) ? 1 : (i == 1) ? 2 : 4;
        config.divisoes = divisoes;
        config.salvar();
        return;
    }
    if (dentro(btExpandirQuadro, x, y)) {
        alternarTelaCheia();
        return;
    }
    for (size_t i = 0; i < btResetZoomQuadros.size() && i < chavesResetZoomQuadros.size(); ++i) {
        if (dentro(btResetZoomQuadros[i], x, y)) {
            zoomsQuadros.erase(chavesResetZoomQuadros[i]);
            return;
        }
    }
    for (size_t i = 0; i < btOcultarQuadros.size() && i < chavesOcultarQuadros.size(); ++i) {
        if (dentro(btOcultarQuadros[i], x, y)) {
            alternarOcultarStream(chavesOcultarQuadros[i]);
            return;
        }
    }
    for (size_t i = 0; i < btMutarQuadros.size() && i < chavesMutarQuadros.size(); ++i) {
        if (dentro(btMutarQuadros[i], x, y)) {
            alternarMuteStream(chavesMutarQuadros[i]);
            return;
        }
    }
    // Clicar num quadro: se estiver com zoom, inicia pan por arrasto; senão põe no palco.
    for (size_t i = 0; i < btQuadros.size() && i < chavesQuadros.size(); ++i) {
        if (!dentro(btQuadros[i], x, y)) continue;
        const std::string& chave = chavesQuadros[i];
        auto itZ = zoomsQuadros.find(chave);
        if (itZ != zoomsQuadros.end() && itZ->second.zoom > 1.01f) {
            arrastandoPan = true;
            chavePan = chave;
            panInicioMouseX = x;
            panInicioMouseY = y;
            panInicioX = itZ->second.panX;
            panInicioY = itZ->second.panY;
            areaPanAtiva = btQuadros[i];
            ::SetCapture(janela);
            return;
        }
        std::lock_guard t(travaTransmissoes);
        noPalco = chave;
        return;
    }
    if (dentro(btMaximizar, x, y)) {
        const bool maximizada = ::IsZoomed(janela);
        ::ShowWindow(janela, maximizada ? SW_RESTORE : SW_MAXIMIZE);
        return;
    }

    if (telaAtual == Tela::Entrada) {
        for (Campo* campo : {&campoNome, &campoServidor, &campoSala, &campoSenha}) {
            campo->focado = dentro(campo->area, x, y);
            if (!campo->focado) campo->tudoSelecionado = false;
        }
        for (size_t i = 0; i < btServidores.size() && i < config.servidoresSalvos.size(); ++i) {
            if (dentro(btServidores[i], x, y)) {
                const auto& s = config.servidoresSalvos[i];
                campoServidor.valor = paraW(s.endereco);
                campoServidor.tudoSelecionado = false;
                campoSala.valor = paraW(s.sala);
                if (!s.apelido.empty()) campoNome.valor = paraW(s.apelido);
                return;
            }
        }
        if (dentro(btEntrar, x, y)) conectar();
        return;
    }

    // Em tela cheia não há painel: qualquer clique que não seja nos controles
    // da barra (que também não existe) é clique no palco, e o palco não faz
    // nada com um clique simples. Sair é duplo clique, Esc ou F11.
    if (telaCheia) return;
    if (dentro(btRecolherPainel, x, y)) {
        painelRecolhido = !painelRecolhido;
        return;
    }
    if (painelRecolhido) return;

    // O que rola só aceita clique dentro da própria janela de rolagem. Sem
    // isto, um item que rolou para debaixo dos botões continuava sendo clicado
    // - invisível, mas ativo.
    const bool naAreaRolavel =
        dentro(areaRolavel, x, y);
    if (!naAreaRolavel) return;

    if (dentro(btEscolher, x, y)) {
        abrirModal();
        return;
    }

    // Slider de volume por stream na barra lateral (vem antes do clique do cartão).
    for (size_t i = 0; i < btVolumesSidebar.size() && i < chavesVolumesSidebar.size(); ++i) {
        if (dentro(btVolumesSidebar[i], x, y)) {
            arrastandoVolumeStream = true;
            chaveVolumeStream = chavesVolumesSidebar[i];
            barraVolumeStreamAtiva = btVolumesSidebar[i];
            ::SetCapture(janela);
            ajustarVolumeStreamPor(x);
            return;
        }
    }

    // Botão de ocultar/mostrar prévia na barra lateral.
    for (size_t i = 0; i < btOcultarSidebar.size() && i < chavesOcultarSidebar.size(); ++i) {
        if (dentro(btOcultarSidebar[i], x, y)) {
            alternarOcultarStream(chavesOcultarSidebar[i]);
            return;
        }
    }

    // Botão de mute por stream na barra lateral (vem antes do clique do cartão).
    for (size_t i = 0; i < btMutarSidebar.size() && i < chavesMutarSidebar.size(); ++i) {
        if (dentro(btMutarSidebar[i], x, y)) {
            alternarMuteStream(chavesMutarSidebar[i]);
            return;
        }
    }

    // Cartao de transmissao: poe aquela no palco.
    for (size_t i = 0; i < btTransmissoes.size() && i < idsTransmissoes.size(); ++i) {
        if (dentro(btTransmissoes[i], x, y)) {
            std::lock_guard t(travaTransmissoes);
            noPalco = idsTransmissoes[i];
            return;
        }
    }

    for (size_t i = 0; i < btQualidades.size(); ++i) {
        if (dentro(btQualidades[i], x, y)) {
            const int novo = static_cast<int>(i);
            if (novo != qualidadeEscolhida) {
                qualidadeEscolhida = novo;
                // Refaz só o encoder: a conexão continua de pé. Ver
                // reiniciarEncode().
                reiniciarEncode();
            }
            return;
        }
    }

    // A barra de volume vem antes dos botoes: ela ocupa a largura toda do
    // painel, e um clique nela nao pode cair em outro controle.
    if (dentro(barraVolume, x, y)) {
        arrastandoVolume = true;
        ::SetCapture(janela);
        ajustarVolumePor(x);
        return;
    }

}

// ---------------------------------------------------------------- desenho

bool Aplicacao::Interno::desenharBotao(const D2D1_RECT_F& area, const std::wstring& rotulo,
                                       bool destaque, bool habilitado) {
    // Apontar um botão desabilitado não acende nada e não vira mãozinha: o
    // ponteiro é a primeira coisa que diz se vale a pena clicar.
    const bool sob = habilitado && apontando(area);

    const auto fundo = destaque ? tema::kVerdeSuave : (sob ? tema::kPainel3 : tema::kPainel2);
    const auto borda = destaque ? tema::kVerdeLinha : (sob ? tema::kVerdeLinha : tema::kLinha);
    const auto corTexto = !habilitado ? tema::kApagado : (destaque ? tema::kVerde : tema::kTexto);

    render.retangulo(area, fundo, tema::kRaioBotao);
    render.contorno(area, borda, tema::kRaioBotao);
    render.texto(rotulo, area, corTexto, Fonte::Botao, DWRITE_TEXT_ALIGNMENT_CENTER);
    return habilitado;
}


// O campo sem o rótulo por cima.
//
// O desenharCampo original escreve o nome do campo ACIMA da área, o que serve
// na tela de entrada, onde ele mesmo posiciona tudo. No modal o rótulo já vem
// desenhado separado, e chamar o outro escreveria duas vezes.
void Aplicacao::Interno::desenharCampoSimples(Campo& campo) {
    render.retangulo(campo.area, tema::kPainel2, tema::kRaioBotao);
    render.contorno(campo.area, campo.focado ? tema::kVerdeLinha : tema::kLinha,
                    tema::kRaioBotao);

    const auto interna = D2D1::RectF(campo.area.left + 14, campo.area.top, campo.area.right - 14,
                                     campo.area.bottom);
    if (campo.valor.empty()) {
        render.texto(campo.dica, interna, tema::kApagado, Fonte::Corpo);
        return;
    }

    const std::wstring exibido =
        campo.senha ? std::wstring(campo.valor.size(), L'•') : campo.valor;
    if (campo.tudoSelecionado) {
        const float larguraTexto = render.larguraDoTexto(exibido, Fonte::Corpo);
        render.retangulo(D2D1::RectF(interna.left - 3, interna.top + 9,
                                     interna.left + larguraTexto + 3, interna.bottom - 9),
                         tema::kVerdeSuave, 4);
    }
    const bool piscar =
        campo.focado && !campo.tudoSelecionado && (::GetTickCount64() / 500) % 2 == 0;
    render.texto(exibido + (piscar ? L"|" : L""), interna, tema::kTexto, Fonte::Corpo);
}

void Aplicacao::Interno::desenharCampo(Campo& campo, const std::wstring& rotulo) {
    render.texto(rotulo, D2D1::RectF(campo.area.left, campo.area.top - 22, campo.area.right,
                                     campo.area.top - 4),
                 tema::kApagado, Fonte::Pequena);

    render.retangulo(campo.area, tema::kPainel2, tema::kRaioBotao);
    render.contorno(campo.area, campo.focado ? tema::kVerdeLinha : tema::kLinha, tema::kRaioBotao);

    const auto interna = D2D1::RectF(campo.area.left + 14, campo.area.top, campo.area.right - 14,
                                     campo.area.bottom);
    if (campo.valor.empty()) {
        render.texto(campo.dica, interna, tema::kApagado, Fonte::Corpo);
    } else {
        const std::wstring exibido =
            campo.senha ? std::wstring(campo.valor.size(), L'•') : campo.valor;
        // Cursor piscando só no campo com foco: sem isso não dá para saber onde
        // a digitação vai cair.
        if (campo.tudoSelecionado) {
            // Fundo verde no texto marcado, para o Ctrl+A ter efeito visível.
            const float larguraTexto = render.larguraDoTexto(exibido, Fonte::Corpo);
            render.retangulo(D2D1::RectF(interna.left - 3, interna.top + 9,
                                         interna.left + larguraTexto + 3, interna.bottom - 9),
                             tema::kVerdeSuave, 4);
        }
        const bool piscar = campo.focado && !campo.tudoSelecionado &&
                            (::GetTickCount64() / 500) % 2 == 0;
        render.texto(exibido + (piscar ? L"|" : L""), interna, tema::kTexto, Fonte::Corpo);
    }
}


// A barra de ações, num cartão logo abaixo da barra de título.
//
// São duas fileiras de propósito, e é o desenho do cliente em Electron: em
// cima o nome da janela e os botões do Windows, que são do sistema; embaixo o
// que é do aplicativo - a marca, o estado da sala e as ações. Misturar os dois
// numa fileira só faz o botão de fechar ficar do lado do de transmitir, e um
// deles vai ser clicado por engano.
void Aplicacao::Interno::desenharBarraDeAcoes() {
    const float larg = render.largura();
    const float topo = tema::kAlturaTitulo + tema::kEspaco;
    const auto barra = D2D1::RectF(tema::kEspaco, topo, larg - tema::kEspaco,
                                   topo + tema::kAlturaAcoes);

    render.retangulo(barra, tema::kPainel, 16);
    render.contorno(barra, tema::kLinha, 16);

    // ---- esquerda: a marca e o estado
    const auto selo = D2D1::RectF(barra.left + 10, barra.top + 9, barra.left + 44,
                                  barra.bottom - 9);
    render.retangulo(selo, tema::kPainel2, 10);
    render.contorno(selo, tema::kLinha, 10);
    render.logo(D2D1::RectF(selo.left + 5, selo.top + 5, selo.right - 5, selo.bottom - 5));

    const bool ligado = conectado.load();
    render.retangulo(D2D1::RectF(barra.left + 56, (barra.top + barra.bottom) / 2 - 4,
                                 barra.left + 64, (barra.top + barra.bottom) / 2 + 4),
                     ligado ? tema::kVerde : tema::kVermelho, 4);

    std::wstring estado = L"Desconectado";
    if (ligado) {
        size_t quantas = 0;
        {
            std::lock_guard trava(travaPares);
            quantas = pares.size() + 1;
        }
        estado = campoSala.valor + L" (" + std::to_wstring(quantas) + L")";
    }
    const float larguraEstado = render.larguraDoTexto(estado, Fonte::Botao);
    render.texto(estado, D2D1::RectF(barra.left + 72, barra.top, barra.right - 460, barra.bottom),
                 ligado ? tema::kTexto : tema::kApagado, Fonte::Botao);

    // Indicador discreto "Ao vivo" ao lado do nome da sala (sem jargão técnico).
    if (ligado && transmitindo) {
        const std::wstring rotuloVivo = L"Ao vivo";
        const float mx = barra.left + 84 + larguraEstado;
        const float vw = render.larguraDoTexto(rotuloVivo, Fonte::Pequena) + 26;
        if (mx + vw < barra.right - 460) {
            const auto pillVivo = D2D1::RectF(mx, barra.top + 15, mx + vw, barra.bottom - 15);
            render.retangulo(pillVivo, tema::kVermelhoSuave, 6);
            render.contorno(pillVivo, tema::kVermelhoLinha, 6);
            icone::aoVivo(render,
                          D2D1::RectF(pillVivo.left + 8, pillVivo.top, pillVivo.left + 16,
                                      pillVivo.bottom),
                          tema::kVermelho, 6.0f);
            render.texto(rotuloVivo,
                         D2D1::RectF(pillVivo.left + 18, pillVivo.top, pillVivo.right - 6,
                                     pillVivo.bottom),
                         tema::kVermelho, Fonte::Pequena);
        }
    }

    // ---- direita: as ações (ordem e estilo fiel ao TopBar.tsx)
    float x = barra.right - 10;

    auto botao = [&](float largura) {
        const auto area = D2D1::RectF(x - largura, barra.top + 10, x, barra.bottom - 10);
        x = area.left - 6;
        return area;
    };

    // Sair / Entrar (igual ao .topbar-connect-btn do greenlabs-desktop).
    btBarraSair = botao(ligado ? 72.0f : 84.0f);
    {
        const bool sob = apontando(btBarraSair);
        if (ligado) {
            render.retangulo(btBarraSair, sob ? tema::cor(0xFF4D5A, 0.22f) : tema::kVermelhoSuave, 10);
            render.contorno(btBarraSair, tema::kVermelhoLinha, 10);
            const auto aIco = D2D1::RectF(btBarraSair.left + 10, btBarraSair.top, btBarraSair.left + 26, btBarraSair.bottom);
            icone::porta(render, aIco, tema::kVermelho, 14.0f, 1.5f);
            render.texto(L"Sair", D2D1::RectF(btBarraSair.left + 28, btBarraSair.top, btBarraSair.right - 8, btBarraSair.bottom),
                         tema::kVermelho, Fonte::Pequena);
            registrarDica(btBarraSair, L"Sair da sala");
        } else {
            render.retangulo(btBarraSair, sob ? tema::kVerde : tema::kVerdeForte, 10);
            render.contorno(btBarraSair, tema::kVerde, 10);
            const auto aIco = D2D1::RectF(btBarraSair.left + 10, btBarraSair.top, btBarraSair.left + 26, btBarraSair.bottom);
            icone::tomada(render, aIco, tema::kFundo, 14.0f, 1.5f);
            render.texto(L"Entrar", D2D1::RectF(btBarraSair.left + 28, btBarraSair.top, btBarraSair.right - 8, btBarraSair.bottom),
                         tema::kFundo, Fonte::Botao);
            registrarDica(btBarraSair, L"Reconectar à sala");
        }
    }

    // Engrenagem (.icon-btn-only.sm).
    btEngrenagem = botao(34);
    {
        const bool sob = apontando(btEngrenagem);
        render.retangulo(btEngrenagem, sob ? tema::kPainel3 : tema::kPainel2, 10);
        render.contorno(btEngrenagem, sob ? tema::kLinhaForte : tema::kLinha, 10);
        icone::engrenagem(render, btEngrenagem, sob ? tema::kTexto : tema::kApagado, 15.0f);
        registrarDica(btEngrenagem, L"Configurações");
    }

    // Copiar link de convite (quando conectado).
    if (ligado) {
        btBarraLink = botao(34);
        const bool sob = apontando(btBarraLink);
        render.retangulo(btBarraLink, sob ? tema::kPainel3 : tema::kPainel2, 10);
        render.contorno(btBarraLink, sob ? tema::kLinhaForte : tema::kLinha, 10);
        icone::link(render, btBarraLink, sob ? tema::kVerde : tema::kApagado, 14.0f);
        registrarDica(btBarraLink, L"Copiar link de convite");
    } else {
        btBarraLink = {};
    }

    // Câmera (.topbar-btn): só aparece se o computador tiver pelo menos 1 câmera.
    if (!cameras.empty()) {
        const bool camAtiva = camerasVivas() > 0;
        btBarraCamera = botao(86);
        const bool sob = apontando(btBarraCamera);
        render.retangulo(btBarraCamera,
                         camAtiva ? tema::kAzulSuave : (sob ? tema::kPainel3 : tema::kPainel2), 10);
        render.contorno(btBarraCamera,
                        camAtiva ? tema::kAzulLinha : (sob ? tema::kLinhaForte : tema::kLinha), 10);
        const auto corC = camAtiva ? tema::kAzul : (sob ? tema::kTexto : tema::kApagado);
        icone::camera(render,
                      D2D1::RectF(btBarraCamera.left + 10, btBarraCamera.top, btBarraCamera.left + 26,
                                  btBarraCamera.bottom),
                      corC, 14.0f);
        render.texto(L"Câmera",
                     D2D1::RectF(btBarraCamera.left + 28, btBarraCamera.top, btBarraCamera.right - 8,
                                 btBarraCamera.bottom),
                     corC, Fonte::Pequena);
        registrarDica(btBarraCamera, L"Escolher câmeras");
    } else {
        btBarraCamera = {};
    }

    // Fontes (Telas / Janelas).
    btBarraFonte = botao(72);
    {
        const bool sob = apontando(btBarraFonte);
        const bool temFonte = !telasLigadas.empty() || !janelasLigadas.empty();
        render.retangulo(btBarraFonte, sob ? tema::kPainel3 : tema::kPainel2, 10);
        render.contorno(btBarraFonte, sob ? tema::kLinhaForte : tema::kLinha, 10);
        const auto corF = (transmitindo && temFonte) ? tema::kVerde : (sob ? tema::kTexto : tema::kApagado);
        icone::monitor(render,
                       D2D1::RectF(btBarraFonte.left + 10, btBarraFonte.top, btBarraFonte.left + 26,
                                   btBarraFonte.bottom),
                       corF, 14.0f);
        render.texto(L"Tela",
                     D2D1::RectF(btBarraFonte.left + 28, btBarraFonte.top, btBarraFonte.right - 8,
                                 btBarraFonte.bottom),
                     corF, Fonte::Pequena);
        registrarDica(btBarraFonte, L"Escolher telas ou janelas");
    }

    // Transmitir / Parar (.topbar-btn.active-live quando ao vivo, CTA verde quando parado).
    btBarraTransmitir = botao(transmitindo ? 88.0f : 112.0f);
    {
        const bool sob = apontando(btBarraTransmitir);
        if (transmitindo) {
            render.retangulo(btBarraTransmitir,
                             sob ? tema::cor(0xFF4D5A, 0.24f) : tema::kVermelhoSuave, 10);
            render.contorno(btBarraTransmitir, tema::kVermelhoLinha, 10);
        } else {
            render.retangulo(btBarraTransmitir, sob ? tema::kVerde : tema::kVerdeForte, 10);
            render.contorno(btBarraTransmitir, tema::kVerde, 10);
        }
        const auto corTexto = transmitindo ? tema::kVermelho : tema::kFundo;
        const std::wstring rotulo = transmitindo ? L"Parar" : L"Transmitir";
        const float larguraTexto = render.larguraDoTexto(rotulo, Fonte::Pequena);
        const float meio = (btBarraTransmitir.left + btBarraTransmitir.right) / 2;
        const float inicio = meio - (larguraTexto + 20) / 2;
        const auto areaIcone =
            D2D1::RectF(inicio, btBarraTransmitir.top, inicio + 14, btBarraTransmitir.bottom);
        if (transmitindo) icone::parar(render, areaIcone, corTexto, 9.0f);
        else icone::transmitir(render, areaIcone, corTexto, 14.0f, 1.6f);
        render.texto(rotulo,
                     D2D1::RectF(inicio + 20, btBarraTransmitir.top, btBarraTransmitir.right,
                                 btBarraTransmitir.bottom),
                     corTexto, Fonte::Pequena);
    }

    // Divisão do palco: três botões grudados, num trilho só (.layout-picker).
    {
        const float largura = 3 * 30 + 8;
        const auto trilho = D2D1::RectF(x - largura, barra.top + 10, x, barra.bottom - 10);
        x = trilho.left - 6;
        render.retangulo(trilho, tema::kPainel2, 10);
        render.contorno(trilho, tema::kLinha, 10);

        btDivisoes.clear();
        for (int i = 0; i < 3; ++i) {
            const auto area = D2D1::RectF(trilho.left + 4 + static_cast<float>(i) * 30,
                                          trilho.top + 4, trilho.left + 4 + static_cast<float>(i + 1) * 30,
                                          trilho.bottom - 4);
            const int quantas = (i == 0) ? 1 : (i == 1) ? 2 : 4;
            const bool ativa = divisoes == quantas;
            const bool sob = !ativa && apontando(area);
            if (ativa) render.retangulo(area, tema::kVerdeSuave, 7);
            else if (sob) render.retangulo(area, tema::kPainel3, 7);
            const auto cor = ativa ? tema::kVerde : (sob ? tema::kTexto : tema::kApagado);
            if (i == 0) {
                icone::umQuadro(render, area, cor);
                registrarDica(area, L"Palco com 1 quadro");
            } else if (i == 1) {
                icone::doisQuadros(render, area, cor);
                registrarDica(area, L"Palco com 2 quadros");
            } else {
                icone::quatroQuadros(render, area, cor);
                registrarDica(area, L"Palco com 4 quadros");
            }
            btDivisoes.push_back(area);
        }
    }

    // Botão rápido 1-clique para ligar/desligar o som da transmissão.
    {
        const bool somOn = audioLigado;
        const bool falhaCap = transmitindo && somOn && !audio.ativo();
        std::wstring rotSom = somOn ? L"Som" : L"Sem som";
        if (somOn && config.modoWhitelistAudio && !config.appAudioUnico.empty()) {
            std::wstring curto = nomeAmigavelApp(config.appAudioUnico);
            if (curto.size() > 10) curto = curto.substr(0, 10) + L"…";
            rotSom = L"Só " + curto;
        }
        const float largSom = render.larguraDoTexto(rotSom, Fonte::Pequena) + 34.0f;
        btBarraAudio = botao(largSom);
        const bool sob = apontando(btBarraAudio);
        const auto fundoSom = falhaCap ? tema::kVermelhoSuave
                                       : (somOn ? tema::kVerdeSuave : (sob ? tema::kPainel3 : tema::kPainel2));
        const auto bordaSom = falhaCap ? tema::kVermelhoLinha
                                       : (somOn ? tema::kVerdeLinha : (sob ? tema::kLinhaForte : tema::kLinha));
        const auto corSom = falhaCap ? tema::kVermelho
                                     : (somOn ? tema::kVerde : (sob ? tema::kTexto : tema::kApagado));
        render.retangulo(btBarraAudio, fundoSom, 10);
        render.contorno(btBarraAudio, bordaSom, 10);
        icone::som(render,
                   D2D1::RectF(btBarraAudio.left + 8, btBarraAudio.top, btBarraAudio.left + 24,
                               btBarraAudio.bottom),
                   corSom, !somOn, 13.0f);
        render.texto(rotSom,
                     D2D1::RectF(btBarraAudio.left + 26, btBarraAudio.top, btBarraAudio.right - 8,
                                 btBarraAudio.bottom),
                     corSom, Fonte::Pequena);
        std::wstring dicaSom = somOn ? L"Clique para desativar o som da transmissão"
                                     : L"Clique para ativar o som da transmissão";
        if (somOn && config.modoWhitelistAudio && !config.appAudioUnico.empty()) {
            dicaSom = L"Som: só " + nomeAmigavelApp(config.appAudioUnico) + L" (clique para mutar)";
        }
        registrarDica(btBarraAudio, dicaSom);
    }

    // Pastilha do ping (.mini-ping).
    if (ligado) {
        const std::wstring texto = std::to_wstring(sinal.pingMs()) + L"ms";
        const float largura = render.larguraDoTexto(texto, Fonte::Pequena) + 26;
        const auto pastilha = botao(largura);
        render.retangulo(pastilha, tema::kPainel2, 10);
        render.contorno(pastilha, tema::kLinha, 10);
        icone::aoVivo(render,
                      D2D1::RectF(pastilha.left + 8, pastilha.top, pastilha.left + 16,
                                  pastilha.bottom),
                      tema::kVerde, 6.0f);
        render.texto(texto,
                     D2D1::RectF(pastilha.left + 18, pastilha.top, pastilha.right - 6,
                                 pastilha.bottom),
                     tema::kTexto, Fonte::Pequena);
    }
}

void Aplicacao::Interno::desenharBarraTitulo() {
    const float larg = render.largura();
    render.retangulo(D2D1::RectF(0, 0, larg, tema::kAlturaTitulo), tema::kPainel);
    render.linha(0, tema::kAlturaTitulo, larg, tema::kAlturaTitulo, tema::kLinha);

    render.logo(D2D1::RectF(12, 7, 12 + 24, tema::kAlturaTitulo - 7));
    render.texto(L"GreenLabs", D2D1::RectF(44, 0, 220, tema::kAlturaTitulo), tema::kTexto,
                 Fonte::Botao);
    render.texto(L"v" GREENLABS_VERSAO_W, D2D1::RectF(124, 0, 200, tema::kAlturaTitulo),
                 tema::kApagado, Fonte::Pequena);

    const float b = tema::kLarguraBotaoTitulo;


    btFechar = D2D1::RectF(larg - b, 0, larg, tema::kAlturaTitulo);
    btMaximizar = D2D1::RectF(larg - 2 * b, 0, larg - b, tema::kAlturaTitulo);
    btMinimizar = D2D1::RectF(larg - 3 * b, 0, larg - 2 * b, tema::kAlturaTitulo);

    // Realce nos tres, como em qualquer barra de titulo do Windows: o de fechar
    // em vermelho, os outros discretos.
    if (apontando(btMinimizar)) render.retangulo(btMinimizar, tema::kPainel3);
    if (apontando(btMaximizar)) render.retangulo(btMaximizar, tema::kPainel3);
    const bool sobFechar = apontando(btFechar);
    if (sobFechar) render.retangulo(btFechar, tema::kVermelho);

    icone::minimizar(render, btMinimizar, tema::kApagado);
    if (::IsZoomed(janela)) {
        icone::restaurar(render, btMaximizar, tema::kApagado);
        registrarDica(btMaximizar, L"Restaurar janela");
    } else {
        icone::maximizar(render, btMaximizar, tema::kApagado);
        registrarDica(btMaximizar, L"Maximizar janela");
    }
    icone::fechar(render, btFechar, sobFechar ? tema::kTexto : tema::kVermelho);
    registrarDica(btMinimizar, L"Minimizar");
    registrarDica(btFechar, L"Minimizar para a bandeja");
}

void Aplicacao::Interno::desenharEntrada() {
    const float larg = render.largura();
    const float alt = render.altura();

    const float largCartao = 560;
    const size_t capacidade = static_cast<size_t>(std::max(0.0f,
        std::min(3.0f, (alt - tema::kAlturaTitulo - 536 - 62) / 40)));
    const size_t servidoresVisiveis = std::min(config.servidoresSalvos.size(), capacidade);
    const float altCartao = 536 + (servidoresVisiveis ? 34 + 40 * static_cast<float>(servidoresVisiveis) : 0);
    const float x = (larg - largCartao) / 2;
    const float y = (alt - altCartao) / 2 + tema::kAlturaTitulo / 2;

    render.retangulo(D2D1::RectF(x, y, x + largCartao, y + altCartao), tema::kPainel,
                     tema::kRaioCartao);
    render.contorno(D2D1::RectF(x, y, x + largCartao, y + altCartao), tema::kLinha,
                    tema::kRaioCartao);

    render.logo(D2D1::RectF(x + largCartao / 2 - 26, y + 24, x + largCartao / 2 + 26, y + 76));
    render.texto(L"Bem-vindo ao GreenLabs",
                 D2D1::RectF(x + 24, y + 86, x + largCartao - 24, y + 126), tema::kTexto,
                 Fonte::Titulo, DWRITE_TEXT_ALIGNMENT_CENTER);
    render.texto(L"Configure seu nome e o servidor para começar.",
                 D2D1::RectF(x + 24, y + 130, x + largCartao - 24, y + 154), tema::kApagado,
                 Fonte::Corpo, DWRITE_TEXT_ALIGNMENT_CENTER);

    const float larguraCampo = largCartao - 72;
    campoNome.area = D2D1::RectF(x + 36, y + 194, x + 36 + larguraCampo, y + 240);
    campoServidor.area = D2D1::RectF(x + 36, y + 278, x + 36 + larguraCampo, y + 324);
    campoSala.area = D2D1::RectF(x + 36, y + 362, x + 36 + larguraCampo * 0.50f - 7, y + 408);
    campoSenha.area = D2D1::RectF(campoSala.area.right + 14, y + 362, x + 36 + larguraCampo, y + 408);

    desenharCampo(campoNome, L"SEU APELIDO");
    desenharCampo(campoServidor, L"SERVIDOR");
    desenharCampo(campoSala, L"SALA");
    desenharCampo(campoSenha, L"SENHA DA SALA (OPCIONAL)");

    render.texto(L"Tela, câmera e som do sistema. Sem cadastro.",
                 D2D1::RectF(x + 36, y + 418, x + largCartao - 36, y + 442),
                 tema::kApagado, Fonte::Pequena);

    btEntrar = D2D1::RectF(x + 36, y + 452, x + 36 + larguraCampo, y + 500);
    desenharBotao(btEntrar, L"ENTRAR NA SALA", true);

    if (!aviso.empty()) {
        render.texto(aviso, D2D1::RectF(x + 36, y + 506, x + largCartao - 36, y + 530),
                     aviso.rfind(L"Conectando", 0) == 0 ? tema::kApagado : tema::kVermelho,
                     Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // Servidores já usados, como atalho. Clicar preenche o campo.
    btServidores.clear();
    if (servidoresVisiveis > 0) {
        float linha = y + 542;
        render.texto(L"SERVIDORES SALVOS",
                     D2D1::RectF(x + 36, linha, x + largCartao - 36, linha + 16), tema::kApagado,
                     Fonte::Pequena);
        linha += 24;

        for (size_t i = 0; i < servidoresVisiveis; ++i) {
            const auto& srv = config.servidoresSalvos[i];
            const auto area = D2D1::RectF(x + 36, linha, x + largCartao - 36, linha + 34);
            btServidores.push_back(area);

            const bool atual = paraUtf8(campoServidor.valor) == srv.endereco &&
                               paraUtf8(campoSala.valor) == srv.sala;
            const bool sob = apontando(area);
            render.retangulo(area, atual ? tema::kVerdeSuave : (sob ? tema::kPainel3 : tema::kPainel2),
                             tema::kRaioBotao);
            render.contorno(area, atual ? tema::kVerdeLinha : tema::kLinha, tema::kRaioBotao);
            std::wstring label = paraW(srv.endereco);
            if (!srv.sala.empty()) label += L"  ·  " + paraW(srv.sala);
            if (!srv.apelido.empty()) label += L" (" + paraW(srv.apelido) + L")";
            render.texto(label,
                         D2D1::RectF(area.left + 14, area.top, area.right - (srv.padrao ? 32 : 14),
                                     area.bottom),
                         atual ? tema::kVerde : tema::kTexto, Fonte::Pequena);
            if (srv.padrao) {
                icone::estrela(render,
                               D2D1::RectF(area.right - 28, area.top + 6, area.right - 8, area.bottom - 6),
                               tema::kAmarelo, true, 12.0f);
            }
            linha += 40;
        }
    }

}

// A tela ao vivo.
//
// Regras do desenho, para as próximas mudanças não desfazerem o que já foi
// resolvido aqui:
//
// - O palco manda. Ele fica com toda a largura e altura que sobrarem; controle
//   nenhum rouba espaço dele.
// - Um item selecionado tem fundo verde OU contorno, nunca os dois. Ter os dois
//   em cada linha era o que deixava o painel visualmente barulhento.
// - Medida de linha é 30 px, não 40. Cabe mais coisa sem apertar nada.
// - O que é diagnóstico fica embaixo, discreto, e só aparece transmitindo.
void Aplicacao::Interno::desenharAoVivo() {
    const float larg = render.largura();
    const float alt = render.altura();

    // Em tela cheia não há painel nem barras: o palco é a janela. Os controles
    // não somem por elegância - é que numa tela cheia eles ficariam por cima da
    // imagem, e a imagem é o motivo de alguém pedir tela cheia.
    const float topo =
        telaCheia ? 0.0f : tema::kAlturaTitulo + 2 * tema::kEspaco + tema::kAlturaAcoes;
    const float painelX =
        telaCheia ? larg : larg - (painelRecolhido ? 64.0f : tema::kLarguraPainelLateral) - tema::kEspaco;

    // Fotografia das transmissões deste quadro. Copiar o essencial sob trava e
    // desenhar fora dela: o desenho é longo e a trava é disputada com a thread
    // que decodifica.
    struct NaTela {
        std::string id;
        std::string dono;
        std::wstring nome;
        ID3D11Texture2D* quadro;
        uint32_t largura;
    };
    std::vector<NaTela> aoVivo;
    {
        std::lock_guard trava(travaTransmissoes);
        for (auto& [id, quem] : transmissoes) {
            if (!quem) continue;
            std::lock_guard tq(quem->travaQuadro);
            aoVivo.push_back({id, quem->dono, paraW(quem->nome), quem->quadro, quem->largura});
        }
        // Palco vazio ou apontando para quem saiu: fica com a primeira que há.
        if (!aoVivo.empty()) {
            const bool valido = std::any_of(aoVivo.begin(), aoVivo.end(),
                                            [&](const NaTela& n) { return n.id == noPalco; });
            if (!valido) noPalco = aoVivo.front().id;
        } else {
            noPalco.clear();
        }
    }

    const NaTela* escolhida = nullptr;
    for (const auto& n : aoVivo) {
        if (n.id == noPalco) { escolhida = &n; break; }
    }

    // ---- o palco
    const auto palco = telaCheia
                           ? D2D1::RectF(0, 0, larg, alt)
                           : D2D1::RectF(tema::kEspaco, topo, painelX - tema::kEspaco,
                                         alt - tema::kEspaco);
    // Palco com cantos retos (0px) para encaixe perfeito com o vídeo D3D11.
    render.retangulo(palco, tema::kFundo, 0.0f);

    // O que cabe no palco, na ordem em que vai aparecer.
    struct Quadro {
        std::string chave;
        std::wstring nome;
        ID3D11Texture2D* imagem;
        bool minha;
        bool camera;
    };
    std::vector<Quadro> quadros;
    if (escolhida && !streamOculta(escolhida->id)) {
        quadros.push_back({escolhida->id, escolhida->nome, escolhida->quadro, false, false});
    }
    for (const auto& n : aoVivo) {
        if (streamOculta(n.id)) continue;
        if (escolhida && n.id == escolhida->id) continue;
        quadros.push_back({n.id, n.nome, n.quadro, false, false});
    }
    if (transmitindo) {
        if (telaLigada(monitorEscolhido) || !janelasCapturadas.empty()) {
            quadros.push_back({"previa", L"Você", previaDaTela(), true, false});
        }
        for (auto& c : camerasAbertas) {
            ID3D11Texture2D* imagem = c->previa(tela.dispositivo(), tela.contexto());
            if (imagem) quadros.push_back({"cam:" + c->id, paraW(c->nome), imagem, true, true});
        }
    }

    const size_t vagas = static_cast<size_t>(divisoes);
    if (quadros.size() > vagas) quadros.resize(vagas);

    btQuadros.clear();
    chavesQuadros.clear();
    btMutarQuadros.clear();
    chavesMutarQuadros.clear();
    btOcultarQuadros.clear();
    chavesOcultarQuadros.clear();
    btResetZoomQuadros.clear();
    chavesResetZoomQuadros.clear();
    btExpandirQuadro = {};

    if (quadros.empty()) {
        // ---- estado vazio
        const float meio = (palco.top + palco.bottom) / 2.0f;
        const float meioX = (palco.left + palco.right) / 2.0f;

        icone::monitor(render, D2D1::RectF(meioX - 22, meio - 74, meioX + 22, meio - 30),
                       tema::kLinhaForte, 40.0f, 2.2f);

        const wchar_t* titulo;
        const wchar_t* dica;
        if (tela.semGPU()) {
            titulo = L"O driver de vídeo caiu";
            dica = L"Sem placa de vídeo não dá para transmitir a tela. "
                   L"Reinicie o computador para voltar ao normal - assistir e "
                   L"a câmera continuam funcionando.";
        } else if (!conectado.load()) {
            titulo = L"Você não está numa sala";
            dica = L"Entre numa sala para ver e ser visto.";
        } else if (!aoVivo.empty()) {
            titulo = L"Prévias ocultas";
            dica = L"Clique no ícone do olho no painel lateral para reexibir.";
        } else {
            titulo = L"Nenhuma transmissão ativa";
            dica = L"Clique em transmitir para começar";
        }
        render.texto(titulo, D2D1::RectF(palco.left, meio - 14, palco.right, meio + 14),
                     tema::kTexto, Fonte::Subtitulo, DWRITE_TEXT_ALIGNMENT_CENTER);
        render.texto(dica, D2D1::RectF(palco.left, meio + 18, palco.right, meio + 42),
                     tema::kApagado, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
        render.contorno(palco, tema::kLinha, 0.0f);
    } else {
        // ---- a grade (cantos retos 0px + borda limpa de 1px, sem overlays fixos)
        const int colunas = (divisoes == 1) ? 1 : 2;
        const int linhas = (divisoes == 4) ? 2 : 1;
        const float vao = (divisoes == 1) ? 0.0f : 4.0f;
        const float largCela = (palco.right - palco.left - vao * (colunas - 1)) / colunas;
        const float altCela = (palco.bottom - palco.top - vao * (linhas - 1)) / linhas;

        for (int i = 0; i < divisoes; ++i) {
            const int coluna = i % colunas;
            const int linha = i / colunas;
            const auto cela = D2D1::RectF(
                palco.left + static_cast<float>(coluna) * (largCela + vao),
                palco.top + static_cast<float>(linha) * (altCela + vao),
                palco.left + static_cast<float>(coluna) * (largCela + vao) + largCela,
                palco.top + static_cast<float>(linha) * (altCela + vao) + altCela);

            if (static_cast<size_t>(i) >= quadros.size()) {
                // Vaga livre (cantos retos 0px).
                render.contorno(cela, tema::kLinha, 0.0f, 1.0f);
                const float meioX = (cela.left + cela.right) / 2;
                const float meioY = (cela.top + cela.bottom) / 2;
                icone::monitor(render, D2D1::RectF(meioX - 14, meioY - 30, meioX + 14, meioY - 2),
                               tema::kLinha, 22.0f, 1.6f);
                render.texto(L"Vaga livre",
                             D2D1::RectF(cela.left, meioY + 6, cela.right, meioY + 26),
                             tema::kLinhaForte, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
                continue;
            }

            const Quadro& q = quadros[static_cast<size_t>(i)];
            const bool ativa = q.chave == noPalco;
            const bool sob = apontando(cela);

            EstadoZoom z{};
            if (auto itZ = zoomsQuadros.find(q.chave); itZ != zoomsQuadros.end()) z = itZ->second;

            render.video(q.chave, q.imagem, cela, z.zoom, z.panX, z.panY);
            if (ativa && divisoes > 1) render.contorno(cela, tema::kVerdeLinha, 0.0f, 1.5f);
            else render.contorno(cela, sob ? tema::kLinhaForte : tema::kLinha, 0.0f, 1.0f);

            // Vídeo totalmente limpo sem sobreposições fixas de nome ou qualidade.
            // Controles discretos aparecem APENAS ao passar o mouse no canto superior direito.
            if (sob) {
                float rx = cela.right - 10.0f;
                const float topBtn = cela.top + 10.0f;
                const float botBtn = topBtn + 32.0f;

                // Botão Tela Cheia
                const auto btExp = D2D1::RectF(rx - 32.0f, topBtn, rx, botBtn);
                apontando(btExp);
                render.retangulo(btExp, tema::cor(0x05070A, 0.80f), 8);
                render.contorno(btExp, tema::kLinhaForte, 8);
                if (telaCheia) icone::encolher(render, btExp, tema::kTexto);
                else icone::expandir(render, btExp, tema::kTexto);
                registrarDica(btExp, telaCheia ? L"Sair da tela cheia (F11)" : L"Tela cheia (F11)");
                btExpandirQuadro = btExp;
                rx = btExp.left - 6.0f;

                if (!q.minha) {
                    // Botão Mute por stream
                    const bool mutado = streamMutada(q.chave);
                    const auto btSom = D2D1::RectF(rx - 32.0f, topBtn, rx, botBtn);
                    const bool sobSom = apontando(btSom);
                    render.retangulo(btSom, mutado ? tema::cor(0xFF4D5A, 0.30f) : tema::cor(0x05070A, 0.80f), 8);
                    render.contorno(btSom, mutado ? tema::kVermelho
                                                  : (sobSom ? tema::kLinhaForte : tema::kLinha), 8);
                    icone::som(render, btSom, mutado ? tema::kVermelho : tema::kTexto, mutado, 13.0f);
                    registrarDica(btSom, mutado ? L"Ativar áudio desta transmissão"
                                                : L"Silenciar esta transmissão");
                    btMutarQuadros.push_back(btSom);
                    chavesMutarQuadros.push_back(q.chave);
                    rx = btSom.left - 6.0f;

                    // Botão Ocultar prévia
                    const auto btOcult = D2D1::RectF(rx - 32.0f, topBtn, rx, botBtn);
                    const bool sobOcult = apontando(btOcult);
                    render.retangulo(btOcult, tema::cor(0x05070A, 0.80f), 8);
                    render.contorno(btOcult, sobOcult ? tema::kLinhaForte : tema::kLinha, 8);
                    icone::olho(render, btOcult, tema::kTexto, false, 13.0f);
                    registrarDica(btOcult, L"Ocultar prévia desta transmissão");
                    btOcultarQuadros.push_back(btOcult);
                    chavesOcultarQuadros.push_back(q.chave);
                    rx = btOcult.left - 6.0f;
                }

                // Pastilha Reset Zoom (ex: "1.5x ✕") quando ampliado
                if (z.zoom > 1.01f) {
                    wchar_t zBuf[24];
                    ::swprintf_s(zBuf, L"%.1fx  ✕", z.zoom);
                    const std::wstring zStr(zBuf);
                    const float zw = render.larguraDoTexto(zStr, Fonte::Pequena) + 18.0f;
                    const auto btZ = D2D1::RectF(rx - zw, topBtn, rx, botBtn);
                    apontando(btZ);
                    render.retangulo(btZ, tema::cor(0x05070A, 0.84f), 8);
                    render.contorno(btZ, tema::kVerdeLinha, 8);
                    render.texto(zStr, btZ, tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
                    registrarDica(btZ, L"Resetar zoom (1.0x)");
                    btResetZoomQuadros.push_back(btZ);
                    chavesResetZoomQuadros.push_back(q.chave);
                }
            }

            btQuadros.push_back(cela);
            chavesQuadros.push_back(q.chave);
        }
    }


    // Em tela cheia acaba aqui. A saída fica escrita num canto, discreta:
    // janela sem borda e sem botão é onde a pessoa se sente presa, e uma linha
    // de texto resolve isso sem pôr moldura de volta na imagem.
    if (telaCheia) {
        render.texto(L"Esc  ou  F11  para sair da tela cheia",
                     D2D1::RectF(larg - 320, alt - 40, larg - 20, alt - 18), tema::kApagado,
                     Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_TRAILING);
        return;
    }

    // ---- painel lateral
    const auto painel = D2D1::RectF(painelX, topo, larg - tema::kEspaco, alt - tema::kEspaco);
    render.retangulo(painel, tema::kPainel, tema::kRaioCartao);
    render.contorno(painel, tema::kLinha, tema::kRaioCartao);

    const float esq = painel.left + 16;
    const float dir = painel.right - 16;
    btRecolherPainel = D2D1::RectF(painel.right - 44, painel.top + 10, painel.right - 10, painel.top + 44);
    render.retangulo(btRecolherPainel, apontando(btRecolherPainel) ? tema::kPainel3 : tema::kPainel2, 10);
    registrarDica(btRecolherPainel, painelRecolhido ? L"Expandir painel lateral" : L"Recolher painel lateral");
    if (painelRecolhido) {
        icone::expandir(render, btRecolherPainel, tema::kApagado, 13.0f);
        size_t totalPessoas = 1;
        {
            std::lock_guard trava(travaPares);
            totalPessoas += pares.size();
        }
        // Duas pastilhas empilhadas com ícone e contador (igual ao SidePanel.tsx).
        const auto pillStr = D2D1::RectF(painel.left + 10, painel.top + 56, painel.right - 10, painel.top + 104);
        render.retangulo(pillStr, tema::kPainel2, 12);
        render.contorno(pillStr, tema::kLinha, 12);
        icone::monitor(render, D2D1::RectF(pillStr.left, pillStr.top + 4, pillStr.right, pillStr.top + 28),
                       aoVivo.empty() ? tema::kApagado : tema::kVerde, 15.0f);
        render.texto(std::to_wstring(aoVivo.size()),
                     D2D1::RectF(pillStr.left, pillStr.top + 28, pillStr.right, pillStr.bottom - 2),
                     aoVivo.empty() ? tema::kApagado : tema::kVerde, Fonte::Pequena,
                     DWRITE_TEXT_ALIGNMENT_CENTER);

        const auto pillUsr = D2D1::RectF(painel.left + 10, painel.top + 114, painel.right - 10, painel.top + 162);
        render.retangulo(pillUsr, tema::kPainel2, 12);
        render.contorno(pillUsr, tema::kLinha, 12);
        icone::pessoas(render, D2D1::RectF(pillUsr.left, pillUsr.top + 4, pillUsr.right, pillUsr.top + 28),
                       tema::kApagado, 15.0f);
        render.texto(std::to_wstring(totalPessoas),
                     D2D1::RectF(pillUsr.left, pillUsr.top + 28, pillUsr.right, pillUsr.bottom - 2),
                     tema::kTexto, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);

        areaRolavel = {};
        btTransmissoes.clear();
        idsTransmissoes.clear();
        btMutarSidebar.clear();
        chavesMutarSidebar.clear();
        btOcultarSidebar.clear();
        chavesOcultarSidebar.clear();
        btVolumesSidebar.clear();
        chavesVolumesSidebar.clear();
        return;
    }
    icone::encolher(render, btRecolherPainel, tema::kApagado, 13.0f);

    render.texto(L"PAINEL DE CONTROLE",
                 D2D1::RectF(esq, painel.top + 14, dir - 36, painel.top + 32), tema::kVerde,
                 Fonte::Pequena);

    // Sem botoes no pe, a lista vai ate a base do painel - so o diagnostico,
    // que aparece transmitindo, reserva espaco.
    const float alturaDiagnostico = transmitindo ? 92.0f : 0.0f;
    const float topoRolavel = painel.top + 42;
    const float fimRolavel = painel.bottom - 16 - alturaDiagnostico;

    areaRolavel = D2D1::RectF(painel.left, topoRolavel, painel.right, fimRolavel);
    alturaVisivel = fimRolavel - topoRolavel;

    // Limita a rolagem ao que o conteúdo do quadro ANTERIOR pedia. Medir e
    // limitar no mesmo quadro seria tarde: o desenho já teria acontecido com o
    // valor errado, e a lista daria um solavanco visível a cada roda.
    const float limiteRolagem = alturaConteudo > alturaVisivel
                                    ? alturaConteudo - alturaVisivel
                                    : 0.0f;
    if (rolagem > limiteRolagem) rolagem = limiteRolagem;

    render.recortar(areaRolavel);
    float y = topoRolavel - rolagem;
    // Ícones desenhados à mão.
    //
    // O Electron usa lucide; aqui não há biblioteca de ícones nem fonte que se
    // possa contar com um glifo de monitor. Dois retângulos e dois círculos
    // dizem a mesma coisa e não dependem de nada estar instalado.
    auto iconeMonitor = [&](float ix, float iy, const D2D1_COLOR_F& cor) {
        render.contorno(D2D1::RectF(ix, iy, ix + 14, iy + 10), cor, 2);
        render.retangulo(D2D1::RectF(ix + 5, iy + 11, ix + 9, iy + 12), cor, 1);
    };
    auto iconePessoas = [&](float ix, float iy, const D2D1_COLOR_F& cor) {
        render.contorno(D2D1::RectF(ix, iy + 1, ix + 7, iy + 8), cor, 4);
        render.contorno(D2D1::RectF(ix + 6, iy + 3, ix + 12, iy + 9), cor, 3);
    };

    // Uma seção no formato do Electron: barra de título verde com contador em
    // cima e o corpo com borda em volta. A borda é desenhada DEPOIS do conteúdo
    // porque só aí se sabe onde ela termina.
    auto abrirSecao = [&](int qualIcone, const std::wstring& titulo) {
        const float topo = y;
        const auto barra = D2D1::RectF(esq, y, dir, y + 34);
        render.retangulo(barra, tema::kPainel2, 11);
        // O canto de baixo da barra é reto: ela encosta no corpo da seção.
        render.retangulo(D2D1::RectF(barra.left, barra.bottom - 11, barra.right, barra.bottom),
                         tema::kPainel2);
        render.linha(barra.left, barra.bottom, barra.right, barra.bottom, tema::kLinha);

        if (qualIcone == 0) iconeMonitor(barra.left + 12, barra.top + 11, tema::kVerde);
        else iconePessoas(barra.left + 12, barra.top + 12, tema::kVerde);

        render.texto(titulo, D2D1::RectF(barra.left + 34, barra.top, barra.right - 12, barra.bottom),
                     tema::kVerde, Fonte::Pequena);
        y += 34;
        return topo;
    };

    auto fecharSecao = [&](float topo) {
        y += 10;
        render.contorno(D2D1::RectF(esq, topo, dir, y), tema::kLinha, 11);
        y += 12;
    };

    auto vazio = [&](const wchar_t* texto) {
        render.texto(texto, D2D1::RectF(esq + 12, y + 8, dir - 12, y + 46), tema::kApagado,
                     Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
        y += 46;
    };

    // ---- o que está indo no ar
    //
    // Uma linha só, e um botão para mudar. A escolha de telas e câmeras mudou
    // de lugar: era uma pilha de listas aqui na lateral e virou o modal, que é
    // onde ela cabe - com miniatura ao vivo de cada tela, em vez de "Monitor 1"
    // e "Monitor 2" para adivinhar.
    {
        std::wstring resumo;
        if (!telasLigadas.empty()) {
            resumo = std::to_wstring(telasLigadas.size()) +
                     (telasLigadas.size() == 1 ? L" tela" : L" telas");
        }
        if (!janelasLigadas.empty()) {
            if (!resumo.empty()) resumo += L", ";
            resumo += std::to_wstring(janelasLigadas.size()) +
                      (janelasLigadas.size() == 1 ? L" janela" : L" janelas");
        }
        const size_t vivas = camerasVivas();
        if (vivas > 0) {
            if (!resumo.empty()) resumo += L" e ";
            resumo += std::to_wstring(vivas) + (vivas == 1 ? L" câmera" : L" câmeras");
        }
        if (resumo.empty()) resumo = L"nada escolhido";

        const auto area = D2D1::RectF(esq, y, dir, y + 42);
        const bool sob = sobre(area) && sobre(areaRolavel);
        if (sob) sobreClicavel = true;
        render.retangulo(area, sob ? tema::kPainel3 : tema::kPainel2, 11);
        render.contorno(area, sob ? tema::kLinhaForte : tema::kLinha, 11);
        iconeMonitor(area.left + 12, area.top + 15, tema::kApagado);
        render.texto(resumo, D2D1::RectF(area.left + 34, area.top, area.right - 66, area.bottom),
                     tema::kTexto, Fonte::Pequena);
        render.texto(L"mudar", D2D1::RectF(area.left, area.top, area.right - 12, area.bottom),
                     tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_TRAILING);
        btEscolher = area;
        y += 54;
    }

    // ---- transmissões, com miniatura ao vivo de cada uma
    {
        const float topo =
            abrirSecao(0, L"Transmissões (" + std::to_wstring(aoVivo.size()) + L")");

        btTransmissoes.clear();
        idsTransmissoes.clear();
        btMutarSidebar.clear();
        chavesMutarSidebar.clear();
        btOcultarSidebar.clear();
        chavesOcultarSidebar.clear();
        btVolumesSidebar.clear();
        chavesVolumesSidebar.clear();

        if (aoVivo.empty()) {
            vazio(L"Nenhuma transmissão ativa no momento.");
        } else {
            y += 10;
            for (const auto& n : aoVivo) {
                const float larguraCartao = dir - esq - 20;
                const float alturaMini = larguraCartao * 9.0f / 16.0f;
                const float alturaCartao = alturaMini + 54.0f;
                const auto cartao = D2D1::RectF(esq + 10, y, dir - 10, y + alturaCartao);
                if (cartao.bottom < areaRolavel.top || cartao.top > areaRolavel.bottom) {
                    btTransmissoes.push_back(cartao);
                    idsTransmissoes.push_back(n.id);
                    y += alturaCartao + 10.0f;
                    continue;
                }

                const bool oculta = streamOculta(n.id);
                const bool ativo = !oculta && n.id == noPalco;
                const bool sob = !ativo && sobre(cartao) && sobre(areaRolavel);
                if (sob) sobreClicavel = true;

                render.retangulo(cartao, ativo ? tema::kVerdeSuave
                                               : (sob ? tema::kPainel3 : tema::kPainel2),
                                 11);
                render.contorno(cartao, ativo ? tema::kVerdeLinha : tema::kLinha, 11);

                const auto areaMini = D2D1::RectF(cartao.left + 5, cartao.top + 5,
                                                  cartao.right - 5, cartao.top + alturaMini);
                render.retangulo(areaMini, tema::kFundo, 0.0f);

                if (oculta) {
                    render.texto(L"Prévia oculta", areaMini, tema::kApagado, Fonte::Pequena,
                                 DWRITE_TEXT_ALIGNMENT_CENTER);
                } else if (ativo) {
                    // Igual ao StreamCard.tsx: não desenha o mesmo vídeo duas vezes.
                    const float mY = (areaMini.top + areaMini.bottom) * 0.5f;
                    icone::monitor(render, D2D1::RectF(areaMini.left, mY - 20, areaMini.right, mY),
                                   tema::kVerde, 18.0f);
                    render.texto(L"Exibindo no palco",
                                 D2D1::RectF(areaMini.left, mY + 4, areaMini.right, mY + 22),
                                 tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
                } else {
                    render.video(n.id, n.quadro, areaMini);
                }

                // Linha 1: Nome + Ocultar (olho) + Mutar (som)
                const float row1Top = areaMini.bottom + 2.0f;
                const float row1Bot = row1Top + 24.0f;
                const float recuoNome = ativo ? 24.0f : 10.0f;
                if (ativo) {
                    icone::aoVivo(render,
                                  D2D1::RectF(cartao.left + 9, row1Top, cartao.left + 20, row1Bot),
                                  tema::kVerde);
                }
                render.texto(n.nome,
                             D2D1::RectF(cartao.left + recuoNome, row1Top, cartao.right - 58, row1Bot),
                             ativo ? tema::kVerde : (oculta ? tema::kApagado : tema::kTexto),
                             Fonte::Pequena);

                // Botão Ocultar/Mostrar
                const auto btOc = D2D1::RectF(cartao.right - 54, row1Top + 1,
                                              cartao.right - 32, row1Bot - 1);
                const bool sobOc = sobre(btOc) && sobre(areaRolavel);
                if (sobOc) {
                    sobreClicavel = true;
                    registrarDica(btOc, oculta ? L"Mostrar prévia no palco"
                                               : L"Ocultar prévia do palco");
                }
                if (oculta || sobOc) {
                    render.retangulo(btOc, oculta ? tema::kAzulSuave : tema::kPainel3, 6);
                }
                icone::olho(render, btOc, oculta ? tema::kAzul : tema::kApagado, oculta, 11.0f);
                btOcultarSidebar.push_back(btOc);
                chavesOcultarSidebar.push_back(n.id);

                // Botão Mute por stream
                const bool mutado = streamMutada(n.id);
                const auto btMut = D2D1::RectF(cartao.right - 28, row1Top + 1,
                                               cartao.right - 6, row1Bot - 1);
                const bool sobMut = sobre(btMut) && sobre(areaRolavel);
                if (sobMut) {
                    sobreClicavel = true;
                    registrarDica(btMut, mutado ? L"Ativar áudio desta transmissão"
                                                : L"Silenciar esta transmissão");
                }
                if (mutado || sobMut) {
                    render.retangulo(btMut, mutado ? tema::cor(0xFF4D5A, 0.22f) : tema::kPainel3, 6);
                }
                icone::som(render, btMut, mutado ? tema::kVermelho : tema::kApagado, mutado, 11.0f);
                btMutarSidebar.push_back(btMut);
                chavesMutarSidebar.push_back(n.id);

                // Linha 2: Slider de volume individual (0-100%)
                const int volPct = volumeStream(n.id);
                const float row2Top = row1Bot + 2.0f;
                const float row2Bot = cartao.bottom - 4.0f;
                const auto sliderArea = D2D1::RectF(cartao.left + 10, row2Top,
                                                    cartao.right - 44, row2Bot);
                if (sobre(sliderArea) && sobre(areaRolavel)) sobreClicavel = true;
                const float trY = (sliderArea.top + sliderArea.bottom) * 0.5f - 2.0f;
                render.retangulo(D2D1::RectF(sliderArea.left, trY, sliderArea.right, trY + 4.0f),
                                 tema::kLinha, 2.0f);
                const float fracV = static_cast<float>(mutado ? 0 : volPct) / 100.0f;
                const float ateV = sliderArea.left + (sliderArea.right - sliderArea.left) * fracV;
                if (ateV > sliderArea.left) {
                    render.retangulo(D2D1::RectF(sliderArea.left, trY, ateV, trY + 4.0f),
                                     mutado ? tema::kApagado : tema::kVerde, 2.0f);
                }
                const float cxV = (std::max)(sliderArea.left + 5.0f,
                                             (std::min)(sliderArea.right - 5.0f, ateV));
                render.retangulo(D2D1::RectF(cxV - 5.0f, trY - 3.0f, cxV + 5.0f, trY + 7.0f),
                                 tema::kTexto, 5.0f);
                render.texto(std::to_wstring(mutado ? 0 : volPct) + L"%",
                             D2D1::RectF(cartao.right - 40, row2Top, cartao.right - 8, row2Bot),
                             mutado ? tema::kVermelho : tema::kApagado, Fonte::Pequena,
                             DWRITE_TEXT_ALIGNMENT_TRAILING);

                btVolumesSidebar.push_back(sliderArea);
                chavesVolumesSidebar.push_back(n.id);

                btTransmissoes.push_back(cartao);
                idsTransmissoes.push_back(n.id);
                y += alturaCartao + 10.0f;
            }
            y -= 10;
        }
        fecharSecao(topo);
    }

    // ---- quem está na sala
    std::vector<Participante> copia;
    {
        std::lock_guard trava(travaPares);
        copia = pares;
    }

    {
        const float topo =
            abrirSecao(1, L"Pessoas (" + std::to_wstring(copia.size() + 1) + L")");
        y += 10;

        // Uma pessoa por linha, com avatar de iniciais e pastilha de ping - o
        // mesmo desenho do .user-row-card do Electron. O ponto verde diz quem
        // está no palco: o palco troca sozinho quando alguém transmite, e nada
        // dizia que aquilo tinha acontecido nem de quem era a tela.
        auto pessoa = [&](const std::wstring& nome, int ping, bool souEu, bool noPalcoAgora) {
            const auto area = D2D1::RectF(esq + 10, y, dir - 10, y + 44);
            render.retangulo(area, noPalcoAgora ? tema::kVerdeSuave : tema::kPainel2, 12);
            render.contorno(area, noPalcoAgora ? tema::kVerdeLinha : tema::kLinha, 12);

            // Avatar: as duas primeiras letras, em maiúsculas.
            std::wstring iniciais = nome.substr(0, 2);
            for (auto& c : iniciais) c = static_cast<wchar_t>(::towupper(c));
            const auto circulo =
                D2D1::RectF(area.left + 8, area.top + 7, area.left + 38, area.top + 37);
            render.retangulo(circulo, tema::kVerdeSuave, 15);
            render.contorno(circulo, tema::kVerdeLinha, 15);
            render.texto(iniciais, circulo, tema::kTexto, Fonte::Pequena,
                         DWRITE_TEXT_ALIGNMENT_CENTER);

            const float direitaNome = ping > 0 ? area.right - 66 : area.right - 12;
            render.texto(nome, D2D1::RectF(area.left + 46, area.top, direitaNome, area.bottom),
                         tema::kTexto, Fonte::Pequena);
            if (souEu) {
                const float largura = render.larguraDoTexto(nome, Fonte::Pequena);
                render.texto(L"(você)",
                             D2D1::RectF(area.left + 52 + largura, area.top, direitaNome,
                                         area.bottom),
                             tema::kVerde, Fonte::Pequena);
            }

            if (ping > 0) {
                const std::wstring texto = std::to_wstring(ping) + L"ms";
                const float largura = render.larguraDoTexto(texto, Fonte::Pequena) + 14;
                const auto pastilha = D2D1::RectF(area.right - 10 - largura, area.top + 12,
                                                  area.right - 10, area.top + 32);
                render.retangulo(pastilha, tema::kVerdeSuave, 6);
                render.contorno(pastilha, tema::kVerdeLinha, 6);
                render.texto(texto, pastilha, tema::kVerde, Fonte::Pequena,
                             DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            y += 50;
        };

        const std::wstring meuNome = campoNome.valor.empty() ? L"Você" : campoNome.valor;
        pessoa(meuNome, static_cast<int>(sinal.pingMs()), true, transmitindo && !escolhida);

        for (const auto& p : copia) {
            const bool estaNoPalco =
                escolhida && !escolhida->dono.empty() && escolhida->dono == p.id;
            pessoa(paraW(p.nome), p.pingMs, false, estaNoPalco);
        }

        y -= 6;
        fecharSecao(topo);
    }

    // ---- volume do que CHEGA da chamada
    //
    // Fica por último porque é ajuste, não escolha: quem abre o painel está
    // procurando quem está na sala, não o volume.
    {
        render.texto(L"VOLUME DE QUEM EU OUÇO", D2D1::RectF(esq, y, dir - 44, y + 14),
                     tema::kApagado, Fonte::Pequena);
        render.texto(std::to_wstring(volumeDaChamada) + L"%",
                     D2D1::RectF(esq, y, dir, y + 14), tema::kTexto, Fonte::Pequena,
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
        y += 22;

        barraVolume = D2D1::RectF(esq, y, dir, y + 18);
        const float trilhoY = y + 7;
        render.retangulo(D2D1::RectF(esq, trilhoY, dir, trilhoY + 5), tema::kLinha, 3);

        const float fracao = static_cast<float>(volumeDaChamada) / 100.0f;
        const float ate = esq + (dir - esq) * fracao;
        if (ate > esq) {
            render.retangulo(D2D1::RectF(esq, trilhoY, ate, trilhoY + 5), tema::kVerde, 3);
        }

        // A bolinha fica presa dentro da barra nas pontas, senão ela some
        // metade para fora no 0 e no 100.
        const float centro = (ate < esq + 7) ? esq + 7 : ((ate > dir - 7) ? dir - 7 : ate);
        render.retangulo(D2D1::RectF(centro - 7, trilhoY - 4, centro + 7, trilhoY + 9),
                         tema::kTexto, 7);
        y += 26;
    }

    // Fim da parte que rola. A altura medida aqui é o que limita a rolagem no
    // quadro seguinte.
    alturaConteudo = (y + rolagem) - topoRolavel;
    render.soltarRecorte();

    // Trilho de rolagem, e só quando há o que rolar.
    //
    // Fininho e encostado na borda: ele existe para dizer "há mais coisa aqui
    // embaixo", não para ser agarrado - quem rola usa a roda.
    if (alturaConteudo > alturaVisivel) {
        const float fracaoVisivel = alturaVisivel / alturaConteudo;
        const float alturaPolegar = alturaVisivel * fracaoVisivel;
        const float andado = (limiteRolagem > 0) ? (rolagem / limiteRolagem) : 0.0f;
        const float y0 = topoRolavel + (alturaVisivel - alturaPolegar) * andado;
        const float x0 = painel.right - 6;
        render.retangulo(D2D1::RectF(x0, y0, x0 + 3, y0 + alturaPolegar), tema::kLinha, 2);
    }

    // ---- pé do painel: só o diagnóstico
    //
    // Os botões SAIR e TRANSMITIR viviam aqui E na barra de cima. Dois botões
    // que fazem a mesma coisa, na mesma tela, obrigam a pessoa a descobrir se
    // são o mesmo - e duas portas lado a lado é pergunta, não interface. Ficou
    // a barra, que é onde o Electron os põe.
    if (!transmitindo) return;

    // Resumo simples no pé do painel (sem jargão técnico).
    float d = painel.bottom - 54;
    auto infoLinha = [&](const std::wstring& rotulo, const std::wstring& valor,
                         const D2D1_COLOR_F& cor) {
        render.texto(rotulo, D2D1::RectF(esq, d, dir, d + 18), tema::kApagado, Fonte::Pequena);
        render.texto(valor, D2D1::RectF(esq, d, dir, d + 18), cor, Fonte::Pequena,
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
        d += 20;
    };

    render.linha(esq, painel.bottom - 64, dir, painel.bottom - 64, tema::kLinha);

    wchar_t buffer[64];
    ::swprintf_s(buffer, L"%s  ·  %.0f fps", kQualidades[qualidadeEscolhida].rotulo, fps);
    infoLinha(L"Vídeo", buffer, tema::kVerde);

    std::wstring estadoAudio = L"Desligado";
    D2D1_COLOR_F corAudio = tema::kApagado;
    if (audioLigado) {
        if (audio.ativo()) {
            if (config.modoWhitelistAudio && !config.appAudioUnico.empty()) {
                estadoAudio = L"Só " + nomeAmigavelApp(config.appAudioUnico);
            } else if (audio.modoInclusao()) {
                estadoAudio = L"Só a janela";
            } else {
                estadoAudio = L"Tudo, menos Discord";
            }
            corAudio = tema::kVerde;
        } else {
            estadoAudio = L"Indisponível";
            corAudio = tema::kVermelho;
        }
    }
    infoLinha(L"Som", estadoAudio, corAudio);
}


// ---------------------------------------------------------------- o modal

void Aplicacao::Interno::abrirModal() {
    modal = Modal::Fonte;
    abaModal = 0;
    rolagemModal = 0;
    alturaConteudoModal = 0;

    // Atualiza câmeras e janelas disponíveis ao abrir o modal.
    cameras = CameraCapture::listar();
    janelasDisponiveis = WindowCapture::listar(janela);

    telasNoModal = telasLigadas;
    janelasNoModal.clear();
    for (HWND h : janelasLigadas) {
        if (::IsWindow(h)) janelasNoModal.push_back(h);
    }
    camerasNoModal = camerasEscolhidas;
    modoAudioNoModal = !audioLigado ? 2 : (config.modoWhitelistAudio ? 1 : 0);
    appAudioNoModal = config.appAudioUnico;
    appsRodando = listarAppsEmExecucao();
    if (modoAudioNoModal == 1 && appAudioNoModal.empty() && !appsRodando.empty()) {
        appAudioNoModal = appsRodando[0];
    }
    qualidadeNoModal = qualidadeEscolhida;

    previasDoModal.clear();
    quadrosDoModal.clear();
    previasDoModal.resize(monitores.size());
    quadrosDoModal.resize(monitores.size());
    for (size_t i = 0; i < monitores.size(); ++i) {
        if (static_cast<int>(i) == monitorEscolhido) continue;  // esse já é o `tela`
        auto captura = std::make_unique<ScreenCapture>();
        if (captura->iniciarCom(tela.dispositivo(), tela.contexto(), static_cast<uint32_t>(i))) {
            previasDoModal[i] = std::move(captura);
        }
    }

    previasJanelasModal.clear();
    previasJanelasModal.resize(janelasDisponiveis.size());
    ultimaPreviaJanela = {};
}

void Aplicacao::Interno::fecharModal() {
    modal = Modal::Nenhum;
    for (auto& p : previasDoModal) {
        if (p) p->parar();
    }
    previasDoModal.clear();
    quadrosDoModal.clear();
    for (size_t i = 0; i < monitores.size(); ++i) {
        render.esquecerVideo("modal:" + std::to_string(i));
    }
    for (auto& j : previasJanelasModal) {
        if (j) j->parar();
    }
    previasJanelasModal.clear();
    for (size_t i = 0; i < janelasDisponiveis.size(); ++i) {
        render.esquecerVideo("modalwin:" + std::to_string(i));
    }
}

void Aplicacao::Interno::confirmarModal() {
    telasLigadas = telasNoModal;
    std::sort(telasLigadas.begin(), telasLigadas.end());
    janelasLigadas = janelasNoModal;
    qualidadeEscolhida = qualidadeNoModal;
    audioLigado = (modoAudioNoModal != 2);
    config.modoWhitelistAudio = (modoAudioNoModal == 1);
    if (modoAudioNoModal == 1) {
        config.appAudioUnico = appAudioNoModal;
    }

    config.telas = telasLigadas;
    config.qualidade = qualidadeEscolhida;
    config.audio = audioLigado;

    const bool precisaTrocarDono = !telasLigadas.empty() && !telaLigada(monitorEscolhido);
    const int novoDono = telasLigadas.empty() ? monitorEscolhido : telasLigadas.front();

    fecharModal();

    aplicarCameras(camerasNoModal);

    if (precisaTrocarDono) {
        trocarPrincipal(novoDono);
    } else if (transmitindo) {
        reiniciarEncode();
    } else {
        config.salvar();
    }

    if (!transmitindo &&
        (!telasLigadas.empty() || !janelasLigadas.empty() || !camerasEscolhidas.empty())) {
        comecarTransmissao();
    }
}

// Mantém as miniaturas do modal vivas: uma cópia por monitor por quadro, e
// miniaturas de janelas atualizadas periodicamente enquanto na aba Janelas.
void Aplicacao::Interno::bombearPreviasDoModal() {
    if (modal != Modal::Fonte) return;

    if (abaModal == 0) {
        for (size_t i = 0; i < previasDoModal.size(); ++i) {
            auto& captura = previasDoModal[i];
            if (!captura) continue;

            QuadroCapturado quadro;
            const auto estado = captura->proximoQuadro(0, quadro);
            if (estado == ResultadoQuadro::PrecisaReiniciar) {
                captura->reiniciar();
                continue;
            }
            if (estado != ResultadoQuadro::Ok || !quadro.textura) continue;

            D3D11_TEXTURE2D_DESC origem{};
            quadro.textura->GetDesc(&origem);
            if (quadrosDoModal[i]) {
                D3D11_TEXTURE2D_DESC atual{};
                quadrosDoModal[i]->GetDesc(&atual);
                if (atual.Width != origem.Width || atual.Height != origem.Height) {
                    quadrosDoModal[i].Reset();
                }
            }
            if (!quadrosDoModal[i]) {
                D3D11_TEXTURE2D_DESC nova = origem;
                nova.Usage = D3D11_USAGE_DEFAULT;
                nova.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                nova.CPUAccessFlags = 0;
                nova.MiscFlags = 0;
                nova.MipLevels = 1;
                nova.ArraySize = 1;
                tela.dispositivo()->CreateTexture2D(&nova, nullptr, &quadrosDoModal[i]);
            }
            if (quadrosDoModal[i]) {
                tela.contexto()->CopyResource(quadrosDoModal[i].Get(), quadro.textura);
            }
            captura->liberarQuadro();
        }
    } else if (abaModal == 1) {
        const auto agora = std::chrono::steady_clock::now();
        if (agora - ultimaPreviaJanela < std::chrono::milliseconds(500)) return;
        ultimaPreviaJanela = agora;

        if (previasJanelasModal.size() != janelasDisponiveis.size()) {
            previasJanelasModal.resize(janelasDisponiveis.size());
        }
        const size_t limite = (std::min)(janelasDisponiveis.size(), static_cast<size_t>(16));
        for (size_t i = 0; i < limite; ++i) {
            if (!previasJanelasModal[i]) {
                auto cap = std::make_unique<WindowCapture>();
                if (cap->iniciar(janelasDisponiveis[i].hwnd, tela.dispositivo(), tela.contexto())) {
                    previasJanelasModal[i] = std::move(cap);
                }
            } else {
                previasJanelasModal[i]->capturarQuadro();
            }
        }
    }
}

void Aplicacao::Interno::desenharModal() {
    // Pé: 6 qualidades (2x3) + seletor simples de som (3 modos + chips se "Só um programa") + confirmar.
    const float alturaPe = (modoAudioNoModal == 1) ? 286.0f : 244.0f;

    if (cameras.empty() && abaModal == 2) abaModal = 0;

    std::vector<std::wstring> abas = {
        L"Telas (" + std::to_wstring(monitores.size()) + L")",
        L"Janelas (" + std::to_wstring(janelasDisponiveis.size()) + L")",
    };
    if (!cameras.empty()) {
        abas.push_back(L"Câmeras (" + std::to_wstring(cameras.size()) + L")");
    }

    std::vector<D2D1_RECT_F> areasDasAbas;
    const auto moldura = desenharMoldura(
        0, L"Escolha o que transmitir",
        cameras.empty() ? L"Escolha uma tela inteira ou uma janela específica."
                        : L"Telas, janelas e câmeras. Dá para marcar mais de uma.",
        alturaPe, abas, abaModal, areasDasAbas);

    btAbaTelas = areasDasAbas.size() > 0 ? areasDasAbas[0] : D2D1_RECT_F{};
    btAbaJanelas = areasDasAbas.size() > 1 ? areasDasAbas[1] : D2D1_RECT_F{};
    btAbaCameras = areasDasAbas.size() > 2 ? areasDasAbas[2] : D2D1_RECT_F{};

    const float x = moldura.cartao.left;
    const float largModal = moldura.cartao.right - moldura.cartao.left;

    // ---- pé
    const float basePe = moldura.basePe;
    const float topoPe = basePe - alturaPe;
    render.linha(x, topoPe, x + largModal, topoPe, tema::kLinha);

    float qy = topoPe + 12;
    render.texto(L"QUALIDADE", D2D1::RectF(x + 20, qy, x + largModal - 20, qy + 14), tema::kApagado,
                 Fonte::Pequena);
    qy += 18;
    btQualidades.clear();
    const float largUtilQ = largModal - 40.0f;
    const float largPillQ = (largUtilQ - 16.0f) / 3.0f;
    for (size_t i = 0; i < std::size(kQualidades); ++i) {
        const size_t col = i % 3;
        const size_t lin = i / 3;
        const float px = x + 20.0f + static_cast<float>(col) * (largPillQ + 8.0f);
        const float py = qy + static_cast<float>(lin) * 32.0f;
        const auto area = D2D1::RectF(px, py, px + largPillQ, py + 26.0f);
        const bool ativa = static_cast<int>(i) == qualidadeNoModal;
        const bool sob = !ativa && apontando(area);
        render.retangulo(area, ativa ? tema::kVerdeSuave : (sob ? tema::kPainel3 : tema::kPainel2),
                         8);
        if (ativa) render.contorno(area, tema::kVerdeLinha, 8);
        else render.contorno(area, tema::kLinha, 8);
        render.texto(kQualidades[i].rotulo, area, ativa ? tema::kVerde : tema::kTexto,
                     Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
        btQualidades.push_back(area);
    }

    // Seletor simples de som (3 modos humanos)
    float ay = qy + 70.0f;
    render.texto(L"SOM DA TRANSMISSÃO", D2D1::RectF(x + 20, ay, x + largModal - 20, ay + 14),
                 tema::kApagado, Fonte::Pequena);
    ay += 18.0f;
    const wchar_t* rotulosSom[3] = {L"Tudo, menos Discord", L"Só um programa", L"Sem som"};
    const float largModo = (largUtilQ - 12.0f) / 3.0f;
    for (int m = 0; m < 3; ++m) {
        const float mx = x + 20.0f + static_cast<float>(m) * (largModo + 6.0f);
        btModalModoAudio[m] = D2D1::RectF(mx, ay, mx + largModo, ay + 30.0f);
        const bool ativo = (modoAudioNoModal == m);
        const bool sob = !ativo && apontando(btModalModoAudio[m]);
        render.retangulo(btModalModoAudio[m],
                         ativo ? (m == 2 ? tema::kVermelhoSuave : tema::kVerdeSuave)
                               : (sob ? tema::kPainel3 : tema::kPainel2),
                         8);
        render.contorno(btModalModoAudio[m],
                        ativo ? (m == 2 ? tema::kVermelhoLinha : tema::kVerdeLinha) : tema::kLinha,
                        8);
        render.texto(rotulosSom[m], btModalModoAudio[m],
                     ativo ? (m == 2 ? tema::kVermelho : tema::kVerde) : tema::kTexto,
                     Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    ay += 36.0f;

    btModalAppsAudio.clear();
    if (modoAudioNoModal == 1) {
        float cx = x + 20.0f;
        const float maxRight = x + largModal - 20.0f;
        const size_t maxChips = (std::min)(appsRodando.size(), static_cast<size_t>(10));
        for (size_t i = 0; i < maxChips; ++i) {
            const std::wstring wapp = nomeAmigavelApp(appsRodando[i]);
            const float wChip = render.larguraDoTexto(wapp, Fonte::Pequena) + 18.0f;
            if (cx + wChip > maxRight) break;
            const auto chip = D2D1::RectF(cx, ay, cx + wChip, ay + 26.0f);
            const bool sel = (appAudioNoModal == appsRodando[i]);
            const bool sob = !sel && apontando(chip);
            render.retangulo(chip, sel ? tema::kAzulSuave : (sob ? tema::kPainel3 : tema::kPainel2), 7);
            render.contorno(chip, sel ? tema::kAzulLinha : tema::kLinha, 7);
            render.texto(wapp, chip, sel ? tema::kAzul : tema::kTexto, Fonte::Pequena,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
            btModalAppsAudio.push_back(chip);
            cx += wChip + 6.0f;
        }
        if (appsRodando.empty()) {
            render.texto(L"Abra um programa com som (ex: Edge, Chrome, Spotify).",
                         D2D1::RectF(x + 20, ay, maxRight, ay + 26.0f), tema::kApagado, Fonte::Pequena);
        }
        ay += 34.0f;
    }

    const int marcadas =
        static_cast<int>(telasNoModal.size() + janelasNoModal.size() + camerasNoModal.size());
    btModalConfirmar = D2D1::RectF(x + 20, ay + 6.0f, x + largModal - 20, ay + 48.0f);
    const bool podeConfirmar = marcadas > 0;
    render.retangulo(btModalConfirmar,
                     podeConfirmar
                         ? (apontando(btModalConfirmar) ? tema::kVerde : tema::kVerdeForte)
                         : tema::kPainel2,
                     11);

    std::wstring rotuloConfirmar = L"MARQUE PELO MENOS UM";
    if (marcadas == 1) rotuloConfirmar = L"TRANSMITIR";
    else if (marcadas > 1) rotuloConfirmar = L"TRANSMITIR OS " + std::to_wstring(marcadas);

    {
        const auto cor = podeConfirmar ? tema::kFundo : tema::kApagado;
        const float largura = render.larguraDoTexto(rotuloConfirmar, Fonte::Botao);
        const float meio = (btModalConfirmar.left + btModalConfirmar.right) / 2;
        const float inicio = meio - (largura + (podeConfirmar ? 26.0f : 0.0f)) / 2;
        if (podeConfirmar) {
            icone::transmitir(render,
                              D2D1::RectF(inicio, btModalConfirmar.top, inicio + 18,
                                          btModalConfirmar.bottom),
                              cor, 16.0f, 1.7f);
        }
        render.texto(rotuloConfirmar,
                     D2D1::RectF(inicio + (podeConfirmar ? 26.0f : 0.0f), btModalConfirmar.top,
                                 btModalConfirmar.right, btModalConfirmar.bottom),
                     cor, Fonte::Botao);
    }

    // ---- corpo: a grade de cartões
    const auto corpo = moldura.corpo;
    areaRolavelModal = corpo;
    const float visivelModal = corpo.bottom - corpo.top;
    const float limiteModal =
        alturaConteudoModal > visivelModal ? alturaConteudoModal - visivelModal : 0.0f;
    if (rolagemModal > limiteModal) rolagemModal = limiteModal;

    render.recortar(corpo);

    btCartoesModal.clear();
    const float largCartao = (corpo.right - corpo.left - 12) / 2;
    const float altMini = largCartao * 9.0f / 16.0f;
    const float altCartao = altMini + 38;

    int coluna = 0;
    float cy = corpo.top - rolagemModal;

    auto cartao = [&](const std::wstring& nome, const std::wstring& detalhe, bool marcado,
                      const std::string& chave, ID3D11Texture2D* imagem) {
        const float cx = corpo.left + coluna * (largCartao + 12);
        const auto area = D2D1::RectF(cx, cy, cx + largCartao, cy + altCartao);
        const bool sob = apontando(area);

        render.retangulo(area, tema::kPainel2, 14);
        render.contorno(area,
                        marcado ? tema::kVerdeLinha : (sob ? tema::kLinhaForte : tema::kLinha), 14);

        const auto areaMini =
            D2D1::RectF(area.left + 8, area.top + 8, area.right - 8, area.top + 8 + altMini);
        render.retangulo(areaMini, tema::kFundo, 0.0f);
        if (imagem || render.temQuadro(chave)) {
            render.video(chave, imagem, areaMini);
        } else {
            render.texto(L"sem imagem ainda", areaMini, tema::kApagado, Fonte::Pequena,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        const auto marca =
            D2D1::RectF(areaMini.right - 28, areaMini.top + 6, areaMini.right - 6, areaMini.top + 28);
        render.retangulo(marca, marcado ? tema::kVerde : tema::kSombraModal, 11);
        if (marcado) {
            icone::visto(render, marca, tema::kFundo);
        } else {
            render.contorno(marca, tema::kLinhaForte, 11);
        }

        render.texto(nome,
                     D2D1::RectF(area.left + 10, areaMini.bottom + 3, area.right - 10,
                                 areaMini.bottom + 21),
                     marcado ? tema::kVerde : tema::kTexto, Fonte::Pequena);
        render.texto(detalhe,
                     D2D1::RectF(area.left + 10, areaMini.bottom + 19, area.right - 10,
                                 area.bottom - 2),
                     tema::kApagado, Fonte::Pequena);

        btCartoesModal.push_back(area);
        if (++coluna == 2) {
            coluna = 0;
            cy += altCartao + 12;
        }
    };

    if (abaModal == 0) {
        for (size_t i = 0; i < monitores.size(); ++i) {
            const int indice = static_cast<int>(i);
            const bool marcada =
                std::find(telasNoModal.begin(), telasNoModal.end(), indice) != telasNoModal.end();
            ID3D11Texture2D* imagem =
                (indice == monitorEscolhido)
                    ? previaDaTela()
                    : (quadrosDoModal.size() > i ? quadrosDoModal[i].Get() : nullptr);
            cartao(L"Monitor " + std::to_wstring(i + 1),
                   std::to_wstring(monitores[i].largura) + L"×" +
                       std::to_wstring(monitores[i].altura),
                   marcada, "modal:" + std::to_string(i), imagem);
        }
    } else if (abaModal == 1) {
        if (janelasDisponiveis.empty()) {
            render.texto(L"Nenhuma janela aberta disponível para captura.",
                         D2D1::RectF(corpo.left, corpo.top + 20, corpo.right, corpo.top + 44),
                         tema::kApagado, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            for (size_t i = 0; i < janelasDisponiveis.size(); ++i) {
                const auto& j = janelasDisponiveis[i];
                const bool marcada =
                    std::find(janelasNoModal.begin(), janelasNoModal.end(), j.hwnd) !=
                    janelasNoModal.end();
                ID3D11Texture2D* imagem =
                    (i < previasJanelasModal.size() && previasJanelasModal[i])
                        ? previasJanelasModal[i]->capturarQuadro()
                        : nullptr;
                std::wstring det = paraW(j.processo);
                if (!det.empty()) det += L" · ";
                det += std::to_wstring(j.largura) + L"×" + std::to_wstring(j.altura);
                cartao(paraW(j.titulo), det, marcada, "modalwin:" + std::to_string(i), imagem);
            }
        }
    } else if (!cameras.empty()) {
        for (const auto& c : cameras) {
            const bool marcada = std::find(camerasNoModal.begin(), camerasNoModal.end(), c.id) !=
                                 camerasNoModal.end();
            CameraAberta* aberta = cameraAberta(c.id);
            ID3D11Texture2D* imagem =
                aberta ? aberta->previa(tela.dispositivo(), tela.contexto()) : nullptr;
            cartao(paraW(c.nome), marcada ? L"ligada" : L"marque para ver", marcada, "cam:" + c.id,
                   imagem);
        }
    }

    if (coluna != 0) cy += altCartao + 12;
    alturaConteudoModal = (cy + rolagemModal) - corpo.top;

    render.soltarRecorte();

    if (alturaConteudoModal > visivelModal) {
        const float fracao = visivelModal / alturaConteudoModal;
        const float alturaPolegar = visivelModal * fracao;
        const float andado = (limiteModal > 0) ? (rolagemModal / limiteModal) : 0.0f;
        const float y0 = corpo.top + (visivelModal - alturaPolegar) * andado;
        render.retangulo(D2D1::RectF(corpo.right + 6, y0, corpo.right + 9, y0 + alturaPolegar),
                         tema::kLinhaForte, 2);
    }
}


// A moldura que os dois modais dividem.
//
// Fundo escuro por cima da janela, cartão no meio, cabeçalho com o quadrado do
// ícone, título, subtítulo e o X, e a fileira de abas. O que muda de um modal
// para o outro é só o que vai dentro - e por isso os dois são idênticos por
// construção, e não por eu ter copiado as medidas de um para o outro e
// lembrado de manter as duas cópias iguais.
Aplicacao::Interno::MolduraModal Aplicacao::Interno::desenharMoldura(
    int qualIcone, const std::wstring& titulo, const std::wstring& subtitulo,
    float alturaPe, const std::vector<std::wstring>& abas, int abaAtiva,
    std::vector<D2D1_RECT_F>& areasDasAbas) {
    const float larg = render.largura();
    const float alt = render.altura();

    render.retangulo(D2D1::RectF(0, 0, larg, alt), tema::kSombraModal);

    const float alturaCabecalho = 72;
    const float alturaAbas = abas.empty() ? 0.0f : 42.0f;

    const float largModal = (std::min)(560.0f, larg - 48.0f);
    const float alturaMinima = alturaCabecalho + alturaAbas + alturaPe + 120;
    const float altModal = (std::max)(alturaMinima, (std::min)(alt - 48.0f, 640.0f));
    const float x = (larg - largModal) / 2;
    const float y = (std::max)(8.0f, (alt - altModal) / 2);
    const auto cartao = D2D1::RectF(x, y, x + largModal, y + altModal);

    render.retangulo(cartao, tema::kFundoModal, 24);
    render.contorno(cartao, tema::kLinha, 24);

    render.linha(x, y + alturaCabecalho, x + largModal, y + alturaCabecalho, tema::kLinha);

    const auto quadradoIcone = D2D1::RectF(x + 20, y + 18, x + 56, y + 54);
    render.retangulo(quadradoIcone, tema::kVerdeSuave, 10);
    if (qualIcone == 0) icone::monitor(render, quadradoIcone, tema::kVerde, 17.0f, 1.7f);
    else icone::engrenagem(render, quadradoIcone, tema::kVerde, 18.0f, 1.7f);

    render.texto(titulo, D2D1::RectF(x + 68, y + 17, x + largModal - 62, y + 39), tema::kTexto,
                 Fonte::Subtitulo);
    render.texto(subtitulo, D2D1::RectF(x + 68, y + 39, x + largModal - 62, y + 57),
                 tema::kApagado, Fonte::Pequena);

    btModalFechar = D2D1::RectF(x + largModal - 52, y + 18, x + largModal - 16, y + 54);
    render.retangulo(btModalFechar, apontando(btModalFechar) ? tema::kPainel3 : tema::kPainel2, 12);
    render.contorno(btModalFechar, tema::kLinha, 12);
    icone::fechar(render, btModalFechar, tema::kTexto);

    areasDasAbas.clear();
    const float topoAbas = y + alturaCabecalho;
    if (!abas.empty()) {
        render.linha(x, topoAbas + alturaAbas, x + largModal, topoAbas + alturaAbas, tema::kLinha);
        float esquerda = x + 20;
        for (size_t i = 0; i < abas.size(); ++i) {
            const float largura = render.larguraDoTexto(abas[i], Fonte::Pequena) + 28;
            const auto area =
                D2D1::RectF(esquerda, topoAbas + 4, esquerda + largura, topoAbas + alturaAbas);
            const bool ativa = static_cast<int>(i) == abaAtiva;
            const bool sob = apontando(area);
            render.texto(abas[i], area,
                         ativa ? tema::kVerde : (sob ? tema::kTexto : tema::kApagado),
                         Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            if (ativa) {
                render.retangulo(D2D1::RectF(area.left, area.bottom - 2, area.right, area.bottom),
                                 tema::kVerde, 1);
            }
            areasDasAbas.push_back(area);
            esquerda = area.right + 8;
        }
    }

    MolduraModal moldura;
    moldura.cartao = cartao;
    moldura.basePe = y + altModal;
    moldura.corpo = D2D1::RectF(x + 20, topoAbas + alturaAbas + 16, x + largModal - 20,
                                moldura.basePe - alturaPe - 14);
    return moldura;
}

void Aplicacao::Interno::abrirConfig() {
    modal = Modal::Config;
    abaConfig = 0;
    rolagemConfig = 0;
    alturaConteudoConfig = 0;
    campoNome.valor = paraW(config.nome);
    campoServidor.valor = paraW(config.servidor);
    campoSala.valor = paraW(config.sala);
    campoNovoApp.valor.clear();
    campoNovoServidor.valor.clear();
    campoNovaSala.valor = L"call1";
    campoNovoApelido.valor.clear();
    appsRodando = listarAppsEmExecucao();
    avisoConfig.clear();
}

void Aplicacao::Interno::desenharConfig() {
    std::vector<D2D1_RECT_F> areasDasAbas;
    const float alturaPe = 76;
    const auto moldura = desenharMoldura(
        1, L"Configurações", L"Conexão, som, servidores e hospedagem local.", alturaPe,
        {L"Conexão", L"Som", L"Servidores", L"Hospedar", L"Diagnóstico"}, abaConfig, areasDasAbas);
    btAbasConfig = areasDasAbas;

    const auto& corpo = moldura.corpo;
    areaRolavelConfig = corpo;
    const float visivelConfig = corpo.bottom - corpo.top;
    const float limiteConfig =
        alturaConteudoConfig > visivelConfig ? alturaConteudoConfig - visivelConfig : 0.0f;
    if (rolagemConfig > limiteConfig) rolagemConfig = limiteConfig;
    if (rolagemConfig < 0) rolagemConfig = 0;

    // Pé: um botão só, de largura cheia, como o "Concluir" do Electron.
    btConfigConcluir = D2D1::RectF(corpo.left, moldura.basePe - 60, corpo.right,
                                   moldura.basePe - 18);
    render.linha(moldura.cartao.left, moldura.basePe - alturaPe, moldura.cartao.right,
                 moldura.basePe - alturaPe, tema::kLinha);
    render.retangulo(btConfigConcluir,
                     apontando(btConfigConcluir) ? tema::kVerde : tema::kVerdeForte, 11);
    {
        const float largura = render.larguraDoTexto(L"CONCLUIR", Fonte::Botao);
        const float meio = (btConfigConcluir.left + btConfigConcluir.right) / 2;
        const float inicio = meio - (largura + 24) / 2;
        icone::visto(render,
                     D2D1::RectF(inicio, btConfigConcluir.top, inicio + 16,
                                 btConfigConcluir.bottom),
                     tema::kFundo, 12.0f, 2.2f);
        render.texto(L"CONCLUIR",
                     D2D1::RectF(inicio + 24, btConfigConcluir.top, btConfigConcluir.right,
                                 btConfigConcluir.bottom),
                     tema::kFundo, Fonte::Botao);
    }

    render.recortar(corpo);
    float y = corpo.top - rolagemConfig;

    auto rotulo = [&](const wchar_t* texto) {
        render.texto(texto, D2D1::RectF(corpo.left, y, corpo.right, y + 14), tema::kApagado,
                     Fonte::Pequena);
        y += 18;
    };

    if (abaConfig == 0) {
        rotulo(L"SEU APELIDO");
        campoNome.area = D2D1::RectF(corpo.left, y, corpo.right, y + 44);
        desenharCampoSimples(campoNome);
        y += 56;

        rotulo(L"SERVIDOR");
        campoServidor.area = D2D1::RectF(corpo.left, y, corpo.right, y + 44);
        desenharCampoSimples(campoServidor);
        y += 56;

        rotulo(L"SALA");
        campoSala.area = D2D1::RectF(corpo.left, y, corpo.right, y + 44);
        desenharCampoSimples(campoSala);
        y += 60;

        const float meio = (corpo.left + corpo.right) / 2;
        btSalvarPadrao = D2D1::RectF(corpo.left, y, meio - 5, y + 40);
        btRestaurar = D2D1::RectF(meio + 5, y, corpo.right, y + 40);

        render.retangulo(btSalvarPadrao,
                         apontando(btSalvarPadrao) ? tema::kPainel3 : tema::kPainel2, 11);
        render.contorno(btSalvarPadrao, tema::kLinha, 11);
        render.texto(L"Salvar como padrão", btSalvarPadrao, tema::kTexto, Fonte::Pequena,
                     DWRITE_TEXT_ALIGNMENT_CENTER);

        render.retangulo(btRestaurar, apontando(btRestaurar) ? tema::kPainel3 : tema::kPainel2, 11);
        render.contorno(btRestaurar, tema::kLinha, 11);
        render.texto(L"Restaurar de fábrica", btRestaurar, tema::kApagado, Fonte::Pequena,
                     DWRITE_TEXT_ALIGNMENT_CENTER);
        y += 52;

        if (!avisoConfig.empty()) {
            render.texto(avisoConfig, D2D1::RectF(corpo.left, y, corpo.right, y + 20),
                         tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 24;
        }

        y += 8;
        render.linha(corpo.left, y, corpo.right, y, tema::kLinha);
        y += 14;
        render.texto(L"ENTRE SÓ EM SERVIDOR DE CONFIANÇA",
                     D2D1::RectF(corpo.left, y, corpo.right, y + 16), tema::kAmarelo,
                     Fonte::Pequena);
        y += 20;
        render.texto(L"Quando vocês não conseguem se conectar direto, sua tela e seu som passam "
                     L"pelo servidor. Quem controla esse servidor consegue gravar o que passa "
                     L"por ele.",
                     D2D1::RectF(corpo.left, y, corpo.right, y + 60), tema::kApagado,
                     Fonte::Pequena);
        y += 64;
    } else if (abaConfig == 1) {
        // ---- Aba Som: 3 modos simples e humanos (sem jargão técnico)
        rotulo(L"QUAL SOM VOCÊ QUER TRANSMITIR?");
        const float largM = (corpo.right - corpo.left - 12.0f) / 3.0f;
        btModoBlacklist = D2D1::RectF(corpo.left, y, corpo.left + largM, y + 36);
        btModoWhitelist = D2D1::RectF(btModoBlacklist.right + 6, y, btModoBlacklist.right + 6 + largM, y + 36);
        btModoSemSom = D2D1::RectF(btModoWhitelist.right + 6, y, corpo.right, y + 36);

        const bool m0 = audioLigado && !config.modoWhitelistAudio;
        const bool m1 = audioLigado && config.modoWhitelistAudio;
        const bool m2 = !audioLigado;

        render.retangulo(btModoBlacklist, m0 ? tema::kVerdeSuave : (apontando(btModoBlacklist) ? tema::kPainel3 : tema::kPainel2), 9);
        render.contorno(btModoBlacklist, m0 ? tema::kVerdeLinha : tema::kLinha, 9);
        render.texto(L"Tudo, menos Discord", btModoBlacklist, m0 ? tema::kVerde : tema::kTexto, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);

        render.retangulo(btModoWhitelist, m1 ? tema::kAzulSuave : (apontando(btModoWhitelist) ? tema::kPainel3 : tema::kPainel2), 9);
        render.contorno(btModoWhitelist, m1 ? tema::kAzulLinha : tema::kLinha, 9);
        render.texto(L"Só um programa", btModoWhitelist, m1 ? tema::kAzul : tema::kTexto, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);

        render.retangulo(btModoSemSom, m2 ? tema::kVermelhoSuave : (apontando(btModoSemSom) ? tema::kPainel3 : tema::kPainel2), 9);
        render.contorno(btModoSemSom, m2 ? tema::kVermelhoLinha : tema::kLinha, 9);
        render.texto(L"Sem som", btModoSemSom, m2 ? tema::kVermelho : tema::kTexto, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
        y += 48;

        btRemoverAppExcluido.clear();
        if (m1) {
            std::wstring selTexto = config.appAudioUnico.empty()
                ? L"Nenhum escolhido ainda — clique em um programa abaixo."
                : (L"Transmitindo o som de: " + nomeAmigavelApp(config.appAudioUnico));
            render.texto(selTexto, D2D1::RectF(corpo.left, y, corpo.right, y + 22),
                         config.appAudioUnico.empty() ? tema::kApagado : tema::kAzul, Fonte::Pequena);
            y += 30;
        } else if (m0) {
            rotulo(L"PROGRAMAS QUE NÃO ENTRAM NO SOM");
            if (config.appsExcluidos.empty()) {
                render.texto(L"Nenhum programa bloqueado.", D2D1::RectF(corpo.left, y, corpo.right, y + 24),
                             tema::kApagado, Fonte::Pequena);
                y += 30;
            } else {
                float cx = corpo.left;
                const float alturaChip = 28.0f;
                for (const auto& app : config.appsExcluidos) {
                    const std::wstring wapp = nomeAmigavelApp(app);
                    const float wChip = render.larguraDoTexto(wapp, Fonte::Pequena) + 38.0f;
                    if (cx + wChip > corpo.right && cx > corpo.left) {
                        cx = corpo.left;
                        y += alturaChip + 8;
                    }
                    const auto chip = D2D1::RectF(cx, y, cx + wChip, y + alturaChip);
                    render.retangulo(chip, tema::kVerdeSuave, 9);
                    render.contorno(chip, tema::kVerdeLinha, 9);
                    render.texto(wapp, D2D1::RectF(chip.left + 10, chip.top, chip.right - 22, chip.bottom),
                                 tema::kVerde, Fonte::Pequena);
                    const auto rem = D2D1::RectF(chip.right - 22, chip.top + 4, chip.right - 4, chip.bottom - 4);
                    icone::fechar(render, rem, apontando(rem) ? tema::kVermelho : tema::kApagado, 8.0f);
                    btRemoverAppExcluido.push_back(rem);
                    cx += wChip + 8;
                }
                y += alturaChip + 14;
            }
        }

        // Programas abertos agora
        {
            render.texto(m1 ? L"PROGRAMAS ABERTOS (CLIQUE PARA ESCOLHER 1)"
                            : L"PROGRAMAS ABERTOS (CLIQUE PARA BLOQUEAR/LIBERAR)",
                         D2D1::RectF(corpo.left, y, corpo.right - 84, y + 16), tema::kApagado,
                         Fonte::Pequena);
            btAtualizarApps = D2D1::RectF(corpo.right - 76, y - 3, corpo.right, y + 19);
            render.retangulo(btAtualizarApps,
                             apontando(btAtualizarApps) ? tema::kPainel3 : tema::kPainel2, 6);
            render.contorno(btAtualizarApps, tema::kLinha, 6);
            render.texto(L"Atualizar", btAtualizarApps, tema::kVerde, Fonte::Pequena,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 24;

            btAppsRodando.clear();
            if (appsRodando.empty()) {
                render.texto(L"Nenhum programa com áudio detectado no momento.",
                             D2D1::RectF(corpo.left, y, corpo.right, y + 24), tema::kApagado,
                             Fonte::Pequena);
                y += 28;
            } else {
                float cx = corpo.left;
                const float alturaChip = 28.0f;
                for (const auto& app : appsRodando) {
                    const std::wstring wapp = nomeAmigavelApp(app);
                    const float wChip = render.larguraDoTexto(wapp, Fonte::Pequena) + 22.0f;
                    if (cx + wChip > corpo.right && cx > corpo.left) {
                        cx = corpo.left;
                        y += alturaChip + 6;
                    }
                    const auto chip = D2D1::RectF(cx, y, cx + wChip, y + alturaChip);
                    const bool marcado = m1
                        ? (config.appAudioUnico == app)
                        : (std::find(config.appsExcluidos.begin(), config.appsExcluidos.end(), app) !=
                           config.appsExcluidos.end());
                    const bool sob = apontando(chip);
                    render.retangulo(chip, marcado ? (m1 ? tema::kAzulSuave : tema::kVerdeSuave)
                                                   : (sob ? tema::kPainel3 : tema::kPainel2),
                                     8);
                    render.contorno(chip, marcado ? (m1 ? tema::kAzulLinha : tema::kVerdeLinha)
                                                  : (sob ? tema::kLinhaForte : tema::kLinha),
                                    8);
                    render.texto(wapp, chip, marcado ? (m1 ? tema::kAzul : tema::kVerde) : tema::kTexto,
                                 Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
                    btAppsRodando.push_back(chip);
                    cx += wChip + 6;
                }
                y += alturaChip + 14;
            }
        }

        rotulo(m1 ? L"OU DIGITE O NOME DO PROGRAMA" : L"ADICIONAR PROGRAMA MANUALMENTE");
        campoNovoApp.area = D2D1::RectF(corpo.left, y, corpo.right - 108, y + 38);
        desenharCampoSimples(campoNovoApp);
        btAdicionarApp = D2D1::RectF(corpo.right - 98, y, corpo.right, y + 38);
        desenharBotao(btAdicionarApp, m1 ? L"Usar" : L"Adicionar", true);
        y += 48;

        btRestaurarApps = D2D1::RectF(corpo.left, y, corpo.right, y + 36);
        desenharBotao(btRestaurarApps, L"Voltar ao padrão (tudo, menos Discord)", false);
        y += 46;

        if (!avisoConfig.empty()) {
            render.texto(avisoConfig, D2D1::RectF(corpo.left, y, corpo.right, y + 20),
                         tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 24;
        }
    } else if (abaConfig == 2) {
        // ---- Aba Servidores: adicionar manualmente + lista com estrela de padrão
        rotulo(L"ADICIONAR SERVIDOR");
        campoNovoServidor.area = D2D1::RectF(corpo.left, y, corpo.right, y + 38);
        desenharCampoSimples(campoNovoServidor);
        y += 46;

        const float meioS = (corpo.left + corpo.right) * 0.5f;
        campoNovaSala.area = D2D1::RectF(corpo.left, y, meioS - 5, y + 38);
        campoNovoApelido.area = D2D1::RectF(meioS + 5, y, corpo.right, y + 38);
        desenharCampoSimples(campoNovaSala);
        desenharCampoSimples(campoNovoApelido);
        y += 46;

        btAdicionarServidor = D2D1::RectF(corpo.left, y, corpo.right, y + 36);
        desenharBotao(btAdicionarServidor, L"Adicionar servidor", true);
        y += 48;

        if (!avisoConfig.empty()) {
            render.texto(avisoConfig, D2D1::RectF(corpo.left, y, corpo.right, y + 20),
                         tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 24;
        }

        render.linha(corpo.left, y, corpo.right, y, tema::kLinha);
        y += 14;
        rotulo(L"SERVIDORES SALVOS");

        btServidoresConfig.clear();
        btFavoritarServidor.clear();
        btRemoverServidor.clear();

        if (config.servidoresSalvos.empty()) {
            render.texto(L"Nenhum servidor salvo ainda.",
                         D2D1::RectF(corpo.left, y + 10, corpo.right, y + 34), tema::kApagado,
                         Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 40;
        } else {
            for (const auto& srv : config.servidoresSalvos) {
                const auto area = D2D1::RectF(corpo.left, y, corpo.right, y + 50);
                const bool atual = srv.endereco == config.servidor && srv.sala == config.sala;
                const bool sob = !atual && apontando(area);
                render.retangulo(area, atual ? tema::kVerdeSuave
                                             : (sob ? tema::kPainel3 : tema::kPainel2),
                                 11);
                render.contorno(area, atual ? tema::kVerdeLinha : tema::kLinha, 11);

                // Estrela (servidor padrão)
                const auto star = D2D1::RectF(area.left + 8, area.top + 11, area.left + 34, area.bottom - 11);
                const bool sobStar = apontando(star);
                icone::estrela(render, star,
                               srv.padrao ? tema::kAmarelo : (sobStar ? tema::kTexto : tema::kApagado),
                               srv.padrao, 13.0f);
                registrarDica(star, srv.padrao ? L"Remover como padrão" : L"Definir como padrão");
                btFavoritarServidor.push_back(star);

                render.texto(paraW(srv.endereco),
                             D2D1::RectF(area.left + 40, area.top + 6, area.right - 92, area.top + 24),
                             atual ? tema::kVerde : tema::kTexto, Fonte::Pequena);
                std::wstring sub = L"sala: " + paraW(srv.sala);
                if (!srv.apelido.empty()) sub += L"  ·  " + paraW(srv.apelido);
                render.texto(sub,
                             D2D1::RectF(area.left + 40, area.top + 25, area.right - 92, area.bottom - 5),
                             tema::kApagado, Fonte::Pequena);

                render.texto(atual ? L"em uso" : L"usar",
                             D2D1::RectF(area.left, area.top, area.right - 44, area.bottom),
                             atual ? tema::kVerde : tema::kApagado, Fonte::Pequena,
                             DWRITE_TEXT_ALIGNMENT_TRAILING);

                const auto remover =
                    D2D1::RectF(area.right - 36, area.top + 14, area.right - 14, area.top + 36);
                icone::fechar(render, remover,
                              apontando(remover) ? tema::kVermelho : tema::kApagado, 9.0f);

                btServidoresConfig.push_back(area);
                btRemoverServidor.push_back(remover);
                y += 58;
            }
        }
    } else if (abaConfig == 3) {
        // ---- Aba Hospedar: servidor local embutido + link público na internet
        const auto est = hospedeiro.estado();

        render.texto(L"Crie seu próprio servidor no seu PC",
                     D2D1::RectF(corpo.left, y, corpo.right, y + 24), tema::kTexto, Fonte::Subtitulo);
        y += 26;
        render.texto(L"Convide amigos direto daqui, sem precisar de servidor externo.",
                     D2D1::RectF(corpo.left, y, corpo.right, y + 20), tema::kApagado, Fonte::Pequena);
        y += 30;

        rotulo(L"PORTA DO SERVIDOR");
        campoPortaHospedar.area = D2D1::RectF(corpo.left, y, corpo.left + 140, y + 38);
        desenharCampoSimples(campoPortaHospedar);

        // Toggle "Abrir link público na internet"
        btHospedarTunel = D2D1::RectF(corpo.left + 152, y, corpo.right, y + 38);
        render.retangulo(btHospedarTunel, apontando(btHospedarTunel) ? tema::kPainel3 : tema::kPainel2, 10);
        render.contorno(btHospedarTunel, tema::kLinha, 10);
        {
            const float tl = btHospedarTunel.left + 12;
            const float tt = btHospedarTunel.top + 8;
            render.retangulo(D2D1::RectF(tl, tt, tl + 38, tt + 22),
                             hospedarTunel ? tema::kVerde : tema::kLinhaForte, 11);
            const float bola = hospedarTunel ? tl + 19 : tl + 3;
            render.retangulo(D2D1::RectF(bola, tt + 3, bola + 16, tt + 19), tema::kTexto, 8);
        }
        render.texto(L"Abrir link público na internet",
                     D2D1::RectF(btHospedarTunel.left + 60, btHospedarTunel.top, btHospedarTunel.right - 8,
                                 btHospedarTunel.bottom),
                     tema::kTexto, Fonte::Pequena);
        y += 48;

        btHospedarBaixarTunel = {};
        if (hospedarTunel && !est.temCloudflared) {
            btHospedarBaixarTunel = D2D1::RectF(corpo.left, y, corpo.right, y + 36);
            desenharBotao(btHospedarBaixarTunel,
                          est.baixandoTunel ? L"Baixando túnel público..." : L"Baixar túnel público (1 clique)",
                          false, !est.baixandoTunel);
            y += 44;
        }

        btHospedarIniciar = D2D1::RectF(corpo.left, y, corpo.right, y + 42);
        {
            const bool sob = apontando(btHospedarIniciar);
            if (est.servidorRodando) {
                render.retangulo(btHospedarIniciar, sob ? tema::cor(0xFF4D5A, 0.25f) : tema::kVermelhoSuave, 11);
                render.contorno(btHospedarIniciar, tema::kVermelhoLinha, 11);
                render.texto(L"PARAR SERVIDOR", btHospedarIniciar, tema::kVermelho, Fonte::Botao,
                             DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                render.retangulo(btHospedarIniciar, sob ? tema::kVerde : tema::kVerdeForte, 11);
                render.texto(L"CRIAR MEU SERVIDOR", btHospedarIniciar, tema::kFundo, Fonte::Botao,
                             DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        y += 52;

        if (!est.erro.empty()) {
            render.texto(paraW(est.erro), D2D1::RectF(corpo.left, y, corpo.right, y + 22),
                         tema::kVermelho, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 26;
        } else if (!avisoConfig.empty()) {
            render.texto(avisoConfig, D2D1::RectF(corpo.left, y, corpo.right, y + 22),
                         tema::kVerde, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 26;
        }

        btCopiarLinkPub = btUsarLinkPub = {};
        btCopiarIpLocal = btUsarIpLocal = {};
        btCopiarIpVpn = btUsarIpVpn = {};

        if (est.servidorRodando) {
            render.linha(corpo.left, y, corpo.right, y, tema::kLinha);
            y += 14;

            auto linhaEndereco = [&](const wchar_t* tituloEnd, const std::string& valor,
                                     D2D1_RECT_F& outCopiar, D2D1_RECT_F& outUsar) {
                rotulo(tituloEnd);
                const auto box = D2D1::RectF(corpo.left, y, corpo.right, y + 40);
                render.retangulo(box, tema::kPainel2, 10);
                render.contorno(box, tema::kLinha, 10);
                render.texto(paraW(valor),
                             D2D1::RectF(box.left + 12, box.top, box.right - 144, box.bottom),
                             tema::kTexto, Fonte::Pequena);
                outCopiar = D2D1::RectF(box.right - 138, box.top + 6, box.right - 74, box.bottom - 6);
                outUsar = D2D1::RectF(box.right - 68, box.top + 6, box.right - 6, box.bottom - 6);
                desenharBotao(outCopiar, L"Copiar", false);
                desenharBotao(outUsar, L"Usar", true);
                y += 48;
            };

            if (!est.linkPublico.empty()) {
                linhaEndereco(L"LINK PÚBLICO (QUALQUER PESSOA NA INTERNET)", est.linkPublico,
                              btCopiarLinkPub, btUsarLinkPub);
            } else if (est.tunelRodando) {
                render.texto(L"Gerando link público...", D2D1::RectF(corpo.left, y, corpo.right, y + 22),
                             tema::kAmarelo, Fonte::Pequena);
                y += 28;
            }
            if (!est.ipVpn.empty()) {
                linhaEndereco(L"REDE VPN (RADMIN / HAMACHI)", est.ipVpn, btCopiarIpVpn, btUsarIpVpn);
            }
            if (!est.ipLocal.empty()) {
                linhaEndereco(L"REDE LOCAL (MESMO WI-FI)", est.ipLocal, btCopiarIpLocal, btUsarIpLocal);
            }
        }
    } else if (abaConfig == 4) {
        render.texto(L"Logs leves, limpeza automática", D2D1::RectF(corpo.left, y, corpo.right, y + 32),
                     tema::kTexto, Fonte::Subtitulo);
        y += 44;
        render.texto(L"Um único arquivo de até 512 KB. Mensagens repetidas são reduzidas. "
                     L"Ao atingir o limite, o arquivo recomeça automaticamente.",
                     D2D1::RectF(corpo.left, y, corpo.right, y + 76), tema::kApagado);
        y += 88;
        btLimparLog = D2D1::RectF(corpo.left, y, corpo.right, y + 44);
        desenharBotao(btLimparLog, L"Limpar logs agora", false);
        y += 56;
        render.texto(avisoConfig, D2D1::RectF(corpo.left, y, corpo.right, y + 28), tema::kVerde);
        y += 36;
    }

    alturaConteudoConfig = (y + rolagemConfig) - corpo.top;
    render.soltarRecorte();

    if (alturaConteudoConfig > visivelConfig) {
        const float fracao = visivelConfig / alturaConteudoConfig;
        const float alturaPolegar = (std::max)(24.0f, visivelConfig * fracao);
        const float andado = (limiteConfig > 0) ? (rolagemConfig / limiteConfig) : 0.0f;
        const float y0 = corpo.top + (visivelConfig - alturaPolegar) * andado;
        render.retangulo(D2D1::RectF(corpo.right + 6, y0, corpo.right + 9, y0 + alturaPolegar),
                         tema::kLinhaForte, 2);
    }
}

void Aplicacao::Interno::copiarTexto(const std::wstring& texto, const std::wstring& msgToast) {
    if (!::OpenClipboard(janela)) return;
    ::EmptyClipboard();
    const size_t bytes = (texto.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        if (void* dst = ::GlobalLock(mem)) {
            std::memcpy(dst, texto.c_str(), bytes);
            ::GlobalUnlock(mem);
            ::SetClipboardData(CF_UNICODETEXT, mem);
        } else {
            ::GlobalFree(mem);
        }
    }
    ::CloseClipboard();
    if (!msgToast.empty()) mostrarToast(msgToast);
}

void Aplicacao::Interno::copiarLinkConvite() {
    const std::wstring srv = campoServidor.valor.empty() ? paraW(config.servidor) : campoServidor.valor;
    const std::wstring sala = campoSala.valor.empty() ? paraW(config.sala) : campoSala.valor;
    const std::wstring url =
        L"https://labs.greencodes.com.br/call?servidor=" + srv + L"&sala=" + sala;
    copiarTexto(url, L"Link copiado!");
}

void Aplicacao::Interno::desenharToast() {
    if (toastTexto.empty()) return;
    if (std::chrono::steady_clock::now() >= toastExpira) {
        toastTexto.clear();
        return;
    }
    const float larg = render.largura();
    const float alt = render.altura();
    const float w = render.larguraDoTexto(toastTexto, Fonte::Botao) + 32.0f;
    const float h = 36.0f;
    const float tx = (larg - w) * 0.5f;
    const float ty = alt - h - 24.0f;
    const auto caixa = D2D1::RectF(tx, ty, tx + w, ty + h);
    render.retangulo(caixa, tema::kFundoModal, 10);
    render.contorno(caixa, tema::kVerdeLinha, 10);
    render.texto(toastTexto, caixa, tema::kVerde, Fonte::Botao, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void Aplicacao::Interno::desenharDica() {
    if (dicaAtual.empty()) return;
    const float larg = render.largura();
    const float alt = render.altura();
    const float w = render.larguraDoTexto(dicaAtual, Fonte::Pequena) + 20.0f;
    const float h = 28.0f;

    float tx = (areaDica.left + areaDica.right - w) * 0.5f;
    float ty = areaDica.bottom + 8.0f;
    if (ty + h > alt - 8.0f) ty = areaDica.top - h - 8.0f;
    if (tx < 8.0f) tx = 8.0f;
    if (tx + w > larg - 8.0f) tx = larg - w - 8.0f;

    const auto caixa = D2D1::RectF(tx, ty, tx + w, ty + h);
    render.retangulo(caixa, tema::kFundoModal, 8);
    render.contorno(caixa, tema::kLinhaForte, 8);
    render.texto(dicaAtual, caixa, tema::kTexto, Fonte::Pequena, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void Aplicacao::Interno::desenhar() {
    render.comecarQuadro();
    render.limpar(tema::kFundo);
    if (!telaCheia) render.fundoAmbiente();

    sobreClicavel = false;
    dicaAtual.clear();

    if (telaAtual == Tela::Entrada) desenharEntrada();
    else desenharAoVivo();

    if (!telaCheia) {
        desenharBarraTitulo();
        if (telaAtual == Tela::AoVivo) desenharBarraDeAcoes();
    }

    if (modal == Modal::Fonte) desenharModal();
    else if (modal == Modal::Config) desenharConfig();

    desenharToast();
    desenharDica();
    render.terminarQuadro();
}

}  // namespace gl
