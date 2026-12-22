#include "network/Midia.h"

#include <variant>

#include "network/Pacer.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "util/Log.h"

namespace gl {
namespace {

// Payload type que usamos quando somos nós que oferecemos. Quando respondemos,
// o número vem da oferta do outro lado - ver escolherH264().
constexpr int kPayloadOpus = 111;
constexpr uint32_t kRelogioAudio = 48000;
constexpr int kPayloadH264 = 96;
constexpr uint32_t kRelogioVideo = 90000;  // o relógio de vídeo do RTP é sempre 90 kHz

// Descobre com que número o outro lado chama H.264.
//
// O payload type é combinado por chamada, não fixo pelo padrão. O Chromium
// oferece 96 para VP8 e põe H.264 em outro número. Enviar H.264 marcado como 96
// faz o navegador decodificar como VP8: ele conecta, recebe os pacotes e não
// mostra nada - vídeo 0x0 e nenhum quadro pintado, sem erro em lugar nenhum.
int escolherH264(const rtc::Description::Media& media) {
    int primeiro = -1;
    for (int pt : media.payloadTypes()) {
        const auto* mapa = media.rtpMap(pt);
        if (!mapa || mapa->format != "H264") continue;

        // packetization-mode=1 é o que permite fatiar um quadro grande em
        // vários pacotes (FU-A). Sem ele só cabe quadro que entra num pacote
        // só, o que nunca acontece com tela em 1080p.
        for (const auto& parametro : mapa->fmtps) {
            if (parametro.find("packetization-mode=1") != std::string::npos) return pt;
        }
        if (primeiro < 0) primeiro = pt;
    }
    return primeiro;
}

// Opus tambem usa payload dinamico. Embora 111 seja o valor mais comum nos
// navegadores, ele nao faz parte do codec: cada oferta pode escolher outro.
// Responder com 111 quando a oferta anunciou, por exemplo, 109 faz o receptor
// descartar todos os pacotes de audio sem encerrar a conexao.
int escolherOpus(const rtc::Description::Media& media) {
    for (int pt : media.payloadTypes()) {
        const auto* mapa = media.rtpMap(pt);
        if (!mapa) continue;

        std::string formato = mapa->format;
        for (char& c : formato) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (formato == "opus") return pt;
    }
    return -1;
}

std::string mensagemDoEstado(rtc::PeerConnection::State estado) {
    using Estado = rtc::PeerConnection::State;
    switch (estado) {
        case Estado::New:          return "novo";
        case Estado::Connecting:   return "procurando caminho";
        case Estado::Connected:    return "conectado";
        case Estado::Disconnected: return "desconectado";
        case Estado::Failed:       return "falhou";
        case Estado::Closed:       return "fechado";
        default:                   return "?";
    }
}

}  // namespace

struct ConexaoPar::Interno {
    std::string par;
    ConfigMidia config;

    std::shared_ptr<rtc::PeerConnection> conexao;
    std::shared_ptr<rtc::Track> faixaVideo;
    std::shared_ptr<rtc::RtpPacketizationConfig> empacotamento;
    std::shared_ptr<Pacer> pacer;

    AoDescrever aoDescrever;
    AoCandidato aoCandidato;
    AoEstado aoEstado;
    AoPedirChave aoPedirChave;
    AoReceberVideo aoReceberVideo;
    AoReceberAudio aoReceberAudio;

    std::shared_ptr<rtc::Track> faixaAudio;
    std::shared_ptr<rtc::RtpPacketizationConfig> empacotamentoAudio;
    uint32_t carimboAudio = 0;
    void montarAudio(std::shared_ptr<rtc::Track> faixa);
    void montarRecepcaoAudio(const std::shared_ptr<rtc::Track>& faixa);
    std::string identificarFaixa(const rtc::Track& faixa) const;

    // Faixas que so recebem. Precisam ser guardadas: solta-las fecha a faixa e
    // o video/audio para de chegar.
    std::vector<std::shared_ptr<rtc::Track>> faixasRecebendo;
    void montarRecepcao(const std::shared_ptr<rtc::Track>& faixa);

    std::atomic<bool> aberta{false};
    std::atomic<uint64_t> pacotes{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> pacotesAudioEnv{0};
    std::atomic<uint64_t> pacotesAudioRec{0};

    // O primeiro quadro precisa ser chave, e o carimbo de tempo do RTP conta a
    // partir do primeiro envio, não do relógio da máquina.
    std::atomic<int64_t> primeiroTempoUs{-1};

    int64_t baseDeTempo(int64_t tempoUs) {
        int64_t esperado = -1;
        primeiroTempoUs.compare_exchange_strong(esperado, tempoUs,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire);
        return primeiroTempoUs.load(std::memory_order_acquire);
    }

    void montarEmpacotador(std::shared_ptr<rtc::Track> faixa);

    std::mutex trava;
    std::string estadoAtual = "novo";
    std::atomic<bool> esperandoResposta{false};
    std::atomic<bool> esperandoPrimeiraChave{true};
    std::map<std::string, int> candidatosPorTipo;
};

ConexaoPar::ConexaoPar(std::string idDoPar, const ConfigMidia& config)
    : d_(std::make_unique<Interno>()) {
    d_->par = std::move(idDoPar);
    d_->config = config;

    rtc::Configuration cfg;
    // STUN descobre o endereço público de cada lado. Resolve a maioria dos
    // casos, e é de graça.
    cfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
    cfg.iceServers.emplace_back("stun:stun1.l.google.com:19302");

    // TURN é o plano B: quando os dois roteadores não deixam a conexão direta
    // acontecer, o vídeo passa por um retransmissor.
    //
    // O padrão do construtor é UDP. Pedir UDP na 443 - que é porta de TLS - não
    // funciona: o servidor não responde e o candidato nunca sai. Cada porta com
    // o transporte que ela realmente atende.
    if (config.usarTurn) {
        cfg.iceServers.emplace_back(rtc::IceServer("openrelay.metered.ca", uint16_t{80},
                                                   "openrelayproject", "openrelayproject",
                                                   rtc::IceServer::RelayType::TurnUdp));
        cfg.iceServers.emplace_back(rtc::IceServer("openrelay.metered.ca", uint16_t{443},
                                                   "openrelayproject", "openrelayproject",
                                                   rtc::IceServer::RelayType::TurnTcp));
    }

    // Negociação na mão. Com a automática, adicionar a faixa já disparava uma
    // oferta por conta própria - e como o outro lado também oferece ao entrar,
    // saíam duas negociações para a mesma conexão. O resultado era dois cards
    // do mesmo participante e nenhum quadro chegando.
    cfg.disableAutoNegotiation = true;

    d_->conexao = std::make_shared<rtc::PeerConnection>(cfg);

    d_->conexao->onLocalDescription([this](rtc::Description descricao) {
        if (d_->aoDescrever) {
            d_->aoDescrever(descricao.typeString(), std::string(descricao));
        }
    });

    d_->conexao->onLocalCandidate([this](rtc::Candidate candidato) {
        // O tipo do candidato conta a história: host = rede local, srflx = o
        // STUN respondeu, relay = o TURN aceitou. Sem srflx nem relay, dois
        // lados em redes diferentes nunca se acham.
        const std::string texto = std::string(candidato);
        const char* tipo = "?";
        if (texto.find("typ host") != std::string::npos) tipo = "local";
        else if (texto.find("typ srflx") != std::string::npos) tipo = "publico";
        else if (texto.find("typ relay") != std::string::npos) tipo = "retransmitido";
        else if (texto.find("typ prflx") != std::string::npos) tipo = "refletido";
        {
            std::lock_guard trava(d_->trava);
            d_->candidatosPorTipo[tipo] += 1;
        }

        if (d_->aoCandidato) d_->aoCandidato(texto, candidato.mid());
    });

    d_->conexao->onGatheringStateChange([this](rtc::PeerConnection::GatheringState estado) {
        if (estado != rtc::PeerConnection::GatheringState::Complete) return;

        // Resumo de uma linha em vez de despejar cada candidato: o que importa é
        // se apareceu algum caminho que sirva para fora da rede local.
        std::string resumo;
        bool soLocalAqui = true;
        {
            std::lock_guard trava(d_->trava);
            for (const auto& [tipo, quantos] : d_->candidatosPorTipo) {
                if (!resumo.empty()) resumo += ", ";
                resumo += std::to_string(quantos) + " " + tipo;
                if (tipo != "local") soLocalAqui = false;
            }
        }
        info("candidatos para {}: {}", d_->par.substr(0, 8),
             resumo.empty() ? "nenhum" : resumo);

        if (soLocalAqui && !resumo.empty()) {
            aviso("so ha caminho pela rede local: quem estiver fora dela nao vai conseguir ver");
        }
    });

    // Quando somos nós que respondemos, a faixa nasce da oferta do outro lado.
    // Criar uma nossa aqui não adianta: o mid seria outro, ela não casaria com
    // nenhuma m-line da oferta e o vídeo simplesmente não sairia - a conexão
    // ficava "conectada" com zero quadro do outro lado.
    d_->conexao->onTrack([this](std::shared_ptr<rtc::Track> faixa) {
        if (!faixa) return;

        if (faixa->description().type() == "audio") {
            bool jaTemSaida = false;
            {
                std::lock_guard t(d_->trava);
                jaTemSaida = (d_->faixaAudio != nullptr);
            }
            if (jaTemSaida) {
                info("faixa de audio para receber de {} (mid {})", d_->par.substr(0, 8),
                     faixa->mid());
                d_->montarRecepcaoAudio(faixa);
                std::lock_guard t(d_->trava);
                d_->faixasRecebendo.push_back(std::move(faixa));
                return;
            }
            d_->montarAudio(std::move(faixa));
            return;
        }
        if (faixa->description().type() != "video") return;

        // Ja temos a faixa de saida: esta e outra, so para receber. E o caso do
        // servidor em modo retransmissor, que abre uma faixa por pessoa que
        // esta transmitindo.
        if (d_->faixaVideo) {
            info("faixa de video para receber de {} (mid {})", d_->par.substr(0, 8),
                 faixa->mid());
            d_->montarRecepcao(faixa);
            d_->faixasRecebendo.push_back(std::move(faixa));
            return;
        }

        info("faixa de video recebida da oferta de {} (mid {})", d_->par.substr(0, 8),
             faixa->mid());

        // O empacotador PRIMEIRO: ele usa setMediaHandler, que substitui a
        // cadeia inteira. Ligar o remontador antes fazia ele ser apagado em
        // seguida, e o video que chegava nunca virava quadro.
        auto copia = faixa;
        d_->montarEmpacotador(std::move(faixa));
        d_->montarRecepcao(copia);
    });

    d_->conexao->onStateChange([this](rtc::PeerConnection::State estado) {
        const bool conectado = estado == rtc::PeerConnection::State::Connected;
        d_->aberta.store(conectado);
        if (conectado) {
            // A conexão acabou de abrir: o que já estava no meio do caminho não
            // serve para começar. Espera o próximo quadro-chave.
            d_->esperandoPrimeiraChave.store(true);
            if (d_->aoPedirChave) d_->aoPedirChave();
        }
        {
            std::lock_guard trava(d_->trava);
            d_->estadoAtual = mensagemDoEstado(estado);
        }
        info("midia com {}: {}", d_->par.substr(0, 8), mensagemDoEstado(estado));
        if (d_->aoEstado) d_->aoEstado(mensagemDoEstado(estado));
    });
}

ConexaoPar::~ConexaoPar() {
    if (d_->conexao) {
        try { d_->conexao->close(); } catch (...) {}
    }
}

void ConexaoPar::aoDescrever(AoDescrever cb) { d_->aoDescrever = std::move(cb); }
void ConexaoPar::aoCandidato(AoCandidato cb) { d_->aoCandidato = std::move(cb); }
void ConexaoPar::aoEstado(AoEstado cb) { d_->aoEstado = std::move(cb); }
void ConexaoPar::aoPedirChave(AoPedirChave cb) { d_->aoPedirChave = std::move(cb); }
void ConexaoPar::aoReceberVideo(AoReceberVideo cb) { d_->aoReceberVideo = std::move(cb); }
void ConexaoPar::aoReceberAudio(AoReceberAudio cb) { d_->aoReceberAudio = std::move(cb); }

void ConexaoPar::enviarAudio(const uint8_t* dados, size_t tamanho, int64_t tempoUs) {
    std::shared_ptr<rtc::Track> faixa;
    std::shared_ptr<rtc::RtpPacketizationConfig> emp;
    {
        std::lock_guard t(d_->trava);
        faixa = d_->faixaAudio;
        emp = d_->empacotamentoAudio;
    }
    if (!faixa || !faixa->isOpen() || !dados || tamanho == 0) return;

    const int64_t primeiroTempoUs = d_->baseDeTempo(tempoUs);

    // Do mesmo relogio do video. Contar pacotes (960 em 960) parece certo e
    // soa certo isolado, mas nao casa com a base do video: o receptor alinha os
    // dois pelos relatorios RTCP e segura a imagem esperando o som. Foi o que
    // produziu dois a tres segundos de atraso.
    const double segundos = static_cast<double>(tempoUs - primeiroTempoUs) / 1'000'000.0;
    if (emp) {
        emp->timestamp =
            emp->startTimestamp +
            static_cast<uint32_t>(segundos * static_cast<double>(kRelogioAudio));
    }

    try {
        faixa->send(reinterpret_cast<const std::byte*>(dados), tamanho);
        if (d_->pacotesAudioEnv.fetch_add(1, std::memory_order_relaxed) == 0) {
            info("primeiro pacote de audio enviado para {} ({} bytes)", d_->par.substr(0, 8),
                 tamanho);
        }
    } catch (const std::exception&) {
    }
}

bool ConexaoPar::pronto() const { return d_->aberta.load(); }
bool ConexaoPar::ofertaPendente() const { return d_->esperandoResposta.load(); }
const std::string& ConexaoPar::idDoPar() const { return d_->par; }
uint64_t ConexaoPar::pacotesEnviados() const { return d_->pacotes.load(); }
uint64_t ConexaoPar::bytesEnviados() const { return d_->bytes.load(); }
uint64_t ConexaoPar::pacotesAudioEnviados() const { return d_->pacotesAudioEnv.load(); }
uint64_t ConexaoPar::pacotesAudioRecebidos() const { return d_->pacotesAudioRec.load(); }

std::string ConexaoPar::estado() const {
    std::lock_guard trava(d_->trava);
    return d_->estadoAtual;
}

std::string ConexaoPar::caminhos() const {
    std::lock_guard trava(d_->trava);
    if (d_->candidatosPorTipo.empty()) return "procurando";

    std::string saida;
    for (const auto& [tipo, quantos] : d_->candidatosPorTipo) {
        if (!saida.empty()) saida += " + ";
        saida += tipo;
    }
    return saida;
}

// montarRecepcao liga o remontador e o consumidor do video que chega.
//
// Os pacotes RTP chegam picados: um quadro-chave de 200 KB vira umas 170
// remessas de 1200 bytes. O H264RtpDepacketizer junta de volta e devolve o
// quadro inteiro em Annex-B, que e exatamente o formato que o decodificador
// espera.
std::string ConexaoPar::Interno::identificarFaixa(const rtc::Track& faixa) const {
    const std::string mid = faixa.description().mid();
    std::string idDaFaixa = mid;
    for (const std::string& atributo : faixa.description().attributes()) {
        const size_t inicio = atributo.find("greenlabs-");
        if (inicio == std::string::npos) continue;
        size_t fim = atributo.find_first_of(" \t\r\n", inicio);
        if (fim == std::string::npos) fim = atributo.size();
        idDaFaixa = atributo.substr(inicio, fim - inicio) + "#" + mid;
        break;
    }
    return idDaFaixa;
}

void ConexaoPar::Interno::montarRecepcao(const std::shared_ptr<rtc::Track>& faixa) {
    const std::string idDaFaixa = identificarFaixa(*faixa);
    info("faixa recebida identificada como {}", idDaFaixa);

    // Uma faixa que SÓ recebe precisa do remontador dela.
    //
    // O onFrame não desempacota nada sozinho: quem transforma pacote RTP em
    // quadro é o H264RtpDepacketizer, e ele precisa estar na cadeia da faixa.
    // A primeira faixa ganhava um de carona, porque o montarEmpacotador monta a
    // cadeia inteira nela; as outras não ganhavam nada, e o onFrame delas nunca
    // era chamado - a faixa existia, os pacotes chegavam, e não virava imagem.
    //
    // Só entra onde ainda não há cadeia: pôr um por cima do empacotador
    // apagaria o caminho de envio, que é o que setMediaHandler faz.
    if (!faixa->getMediaHandler()) {
        auto remontador = std::make_shared<rtc::H264RtpDepacketizer>(
            rtc::NalUnit::Separator::LongStartSequence);

        // PLI: é como se pede quadro-chave a quem publica. Sem responder, a
        // imagem fica quebrada até o próximo IDR espontâneo.
        remontador->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        faixa->setMediaHandler(remontador);
    }

    faixa->onFrame([this, idDaFaixa](rtc::binary dados, rtc::FrameInfo) {
        if (aoReceberVideo && !dados.empty()) {
            aoReceberVideo(dados.data(), dados.size(), idDaFaixa);
        }
    });
}

void ConexaoPar::Interno::montarEmpacotador(std::shared_ptr<rtc::Track> faixa) {
    const rtc::SSRC ssrc = 42;

    // Quando a faixa veio de uma oferta do outro lado, o número do H.264 é o
    // dele. Quando fomos nós que oferecemos, é o nosso.
    uint8_t payload = static_cast<uint8_t>(kPayloadH264);
    if (const int doOutroLado = escolherH264(faixa->description()); doOutroLado >= 0) {
        payload = static_cast<uint8_t>(doOutroLado);
    } else {
        erro("o outro lado nao ofereceu H.264; o video nao vai aparecer para ele");
    }
    info("video com {} usando payload type {}", par.substr(0, 8), payload);

    // A faixa que veio de uma oferta remota não declara SSRC nenhum: ela nasceu
    // recvonly do outro lado. Sem um `a=ssrc:` na nossa resposta, o navegador
    // recebe os pacotes e não sabe para qual receptor entregar - eles chegam no
    // transporte (dá para ver os bytes subindo nas estatísticas) e são
    // descartados antes de virar vídeo. Declarar o SSRC é o que amarra os dois.
    try {
        auto descricao = faixa->description();
        // msid pelo mesmo motivo do outro caminho: sem ele o Chromium nao
        // associa a faixa a nenhuma MediaStream.
        descricao.addSSRC(ssrc, "greenlabs-tela", "greenlabs", "tela");
        faixa->setDescription(std::move(descricao));
    } catch (const std::exception& e) {
        erro("nao foi possivel declarar o SSRC: {}", e.what());
    }

    empacotamento = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "greenlabs-tela",
                                                                 payload, kRelogioVideo);

    // LongStartSequence: o encoder do Media Foundation entrega Annex-B
    // (00 00 00 01 antes de cada unidade NAL), e é assim que o empacotador sabe
    // onde uma termina e a outra começa.
    auto empacotador = std::make_shared<rtc::H264RtpPacketizer>(
        rtc::NalUnit::Separator::StartSequence, empacotamento);

    // Relatórios RTCP: é por eles que o outro lado avisa que perdeu pacote e
    // pede quadro-chave. Sem isso a imagem fica quebrada até o próximo IDR.
    empacotador->addToChain(std::make_shared<rtc::RtcpSrReporter>(empacotamento));
    empacotador->addToChain(std::make_shared<rtc::RtcpNackResponder>());

    // PLI é como o outro lado diz "estou perdido, me manda um quadro-chave".
    // Ignorar isso é o que deixava a tela preta para sempre: ele pedia, nós não
    // respondíamos, e sem IDR o decodificador dele nunca começava.
    empacotador->addToChain(std::make_shared<rtc::PliHandler>([this] {
        esperandoPrimeiraChave.store(true);
        if (aoPedirChave) aoPedirChave();
    }));

    // O empacotador na raiz e o remontador encadeado atras. Ja tentei o
    // contrario, achando que o video que chegava se perdia - nao se perdia: a
    // taxa baixa era o navegador de teste, que em aba de fundo cai para um
    // quadro por segundo. Com o remontador na raiz o ENVIO e que parava.
    auto remontador = std::make_shared<rtc::H264RtpDepacketizer>(
        rtc::NalUnit::Separator::LongStartSequence);
    empacotador->addToChain(remontador);

    // O pacer por último, que é onde ele tem de estar: depois de tudo que
    // produz pacote, imediatamente antes do transporte. Sem ele o quadro-chave
    // sai como uma rajada única e entope a fila do roteador, e aí a internet
    // inteira da casa piora enquanto se transmite.
    pacer = std::make_shared<Pacer>(config.bitrate);
    empacotador->addToChain(pacer);

    faixa->setMediaHandler(empacotador);
    faixaVideo = std::move(faixa);
}

void ConexaoPar::Interno::montarRecepcaoAudio(const std::shared_ptr<rtc::Track>& faixa) {
    const std::string idDaFaixa = identificarFaixa(*faixa);
    info("faixa de audio recebida identificada como {}", idDaFaixa);

    if (!faixa->getMediaHandler()) {
        auto remontador = std::make_shared<rtc::OpusRtpDepacketizer>();
        remontador->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        faixa->setMediaHandler(remontador);
    }

    // OpusRtpDepacketizer entrega quadros via onFrame (e não onMessage).
    faixa->onFrame([this, idDaFaixa](rtc::binary dados, rtc::FrameInfo) {
        if (dados.empty()) return;
        if (pacotesAudioRec.fetch_add(1, std::memory_order_relaxed) == 0) {
            info("primeiro pacote de audio recebido na faixa {} ({} bytes)", idDaFaixa,
                 dados.size());
        }
        if (aoReceberAudio) aoReceberAudio(dados.data(), dados.size(), idDaFaixa);
    });
}

// montarAudio liga o empacotador e o consumidor da faixa de audio.
//
// Opus nao precisa de fragmentacao: um quadro de 20 ms cabe folgado num pacote
// RTP. Por isso o empacotador generico serve, sem nada especifico de codec.
void ConexaoPar::Interno::montarAudio(std::shared_ptr<rtc::Track> faixa) {
    {
        std::lock_guard t(trava);
        if (faixaAudio) return;
    }

    uint8_t payload = static_cast<uint8_t>(kPayloadOpus);
    if (const int doOutroLado = escolherOpus(faixa->description()); doOutroLado >= 0) {
        payload = static_cast<uint8_t>(doOutroLado);
    } else {
        erro("o outro lado nao ofereceu Opus; o audio nao vai tocar para ele");
    }

    // Declara o SSRC na nossa resposta. Sem isto o servidor recebe o RTP e nao
    // sabe a quem entregar - ele registra "Incoming unhandled RTP ssrc(43),
    // OnTrack will not be fired" e o audio some sem erro nenhum do nosso lado.
    try {
        auto descricao = faixa->description();
        descricao.addSSRC(43, "greenlabs-som", "greenlabs", "som");
        faixa->setDescription(std::move(descricao));
    } catch (const std::exception& e) {
        erro("nao foi possivel declarar o SSRC do audio: {}", e.what());
    }

    auto emp = std::make_shared<rtc::RtpPacketizationConfig>(
        43, "greenlabs-som", payload, kRelogioAudio);

    auto empacotador = std::make_shared<rtc::RtpPacketizer>(emp);
    empacotador->addToChain(std::make_shared<rtc::RtcpSrReporter>(emp));
    empacotador->addToChain(std::make_shared<rtc::RtcpNackResponder>());
    empacotador->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
    empacotador->addToChain(std::make_shared<rtc::OpusRtpDepacketizer>());
    faixa->setMediaHandler(empacotador);

    const std::string idDaFaixa = identificarFaixa(*faixa);
    // OpusRtpDepacketizer entrega quadros via onFrame (não onMessage!).
    faixa->onFrame([this, idDaFaixa](rtc::binary dados, rtc::FrameInfo) {
        if (dados.empty()) return;
        if (pacotesAudioRec.fetch_add(1, std::memory_order_relaxed) == 0) {
            info("primeiro pacote de audio recebido na faixa {} ({} bytes)", idDaFaixa,
                 dados.size());
        }
        if (aoReceberAudio) aoReceberAudio(dados.data(), dados.size(), idDaFaixa);
    });

    {
        std::lock_guard t(trava);
        empacotamentoAudio = std::move(emp);
        faixaAudio = std::move(faixa);
    }
    info("faixa de audio pronta com {} usando payload type {}", par.substr(0, 8), payload);
}

bool ConexaoPar::prepararFaixa() {
    if (d_->faixaVideo) return true;
    try {
        rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
        video.addH264Codec(kPayloadH264);
        // O msid e o que faz o Chromium associar a faixa a uma MediaStream.
        // Sem ele, event.streams chega vazio do outro lado - e os clientes de
        // Electron e Android descartam faixa sem stream, entao o video nunca
        // aparecia para eles mesmo com tudo conectado e enviando.
        video.addSSRC(42, "greenlabs-tela", "greenlabs", "tela");
        d_->montarEmpacotador(d_->conexao->addTrack(video));

        // Faixa de audio na mesma negociacao. Declarar depois exigiria uma
        // segunda oferta, e duas negociacoes seguidas para a mesma conexao e
        // exatamente o que costuma dar colisao.
        rtc::Description::Audio som("audio", rtc::Description::Direction::SendRecv);
        som.addOpusCodec(kPayloadOpus);
        som.addSSRC(43, "greenlabs-som", "greenlabs", "som");
        d_->montarAudio(d_->conexao->addTrack(som));
        return true;
    } catch (const std::exception& e) {
        erro("nao foi possivel preparar a faixa para {}: {}", d_->par.substr(0, 8), e.what());
        return false;
    }
}

bool ConexaoPar::oferecer() {
    if (!prepararFaixa()) return false;
    try {
        d_->conexao->setLocalDescription(rtc::Description::Type::Offer);
        d_->esperandoResposta.store(true);
        info("oferta enviada para {}", d_->par.substr(0, 8));
        return true;
    } catch (const std::exception& e) {
        erro("nao foi possivel oferecer para {}: {}", d_->par.substr(0, 8), e.what());
        return false;
    }
}

void ConexaoPar::receberDescricao(const std::string& tipo, const std::string& sdp) {
    try {
        {
            // Resumo das m-lines da descrição recebida, lido do texto do SDP.
            //
            // "offer aceita" sozinho não diz nada quando o vídeo não aparece:
            // não dá para saber se o servidor mandou faixa nova, se reaproveitou
            // a que já existia, nem em que direção. Uma linha com o tipo, o mid
            // e a direção de cada m-line responde as três de uma vez.
            std::string resumo;
            std::string tipoDaLinha;
            size_t pos = 0;
            while (pos < sdp.size()) {
                size_t fim = sdp.find('\n', pos);
                if (fim == std::string::npos) fim = sdp.size();
                std::string linha = sdp.substr(pos, fim - pos);
                while (!linha.empty() && (linha.back() == '\r' || linha.back() == ' ')) {
                    linha.pop_back();
                }
                pos = fim + 1;

                if (linha.rfind("m=", 0) == 0) {
                    const size_t espaco = linha.find(' ');
                    tipoDaLinha = linha.substr(2, espaco == std::string::npos ? 0 : espaco - 2);
                } else if (linha.rfind("a=mid:", 0) == 0) {
                    if (!resumo.empty()) resumo += " | ";
                    resumo += tipoDaLinha + " mid " + linha.substr(6);
                } else if (linha == "a=sendrecv" || linha == "a=sendonly" ||
                           linha == "a=recvonly" || linha == "a=inactive") {
                    resumo += " " + linha.substr(2);
                }
            }
            info("[sdp] {} de {}: {}", tipo, d_->par.substr(0, 8), resumo);
        }

        d_->conexao->setRemoteDescription(rtc::Description(sdp, tipo));
        if (tipo == "answer") {
            d_->esperandoResposta.store(false);
        } else {
            // Com a negociação na mão, a resposta não sai sozinha: é aqui que
            // ela é gerada, e o onLocalDescription a manda pela sinalização.
            d_->conexao->setLocalDescription(rtc::Description::Type::Answer);
        }
        info("{} de {} aceita", tipo, d_->par.substr(0, 8));
    } catch (const std::exception& e) {
        erro("{} de {} recusada: {}", tipo, d_->par.substr(0, 8), e.what());
    }
}

void ConexaoPar::receberCandidato(const std::string& candidato, const std::string& mid) {
    try {
        d_->conexao->addRemoteCandidate(rtc::Candidate(candidato, mid));
    } catch (const std::exception&) {
        // Candidato inválido acontece o tempo todo (rede que sumiu, formato de
        // outro navegador). Não é motivo para derrubar a chamada.
    }
}

void ConexaoPar::enviarVideo(const uint8_t* anexoB, size_t tamanho, int64_t tempoUs,
                             bool chave, bool variosDestinos) {
    if (!d_->faixaVideo || !d_->aberta.load() || tamanho == 0) return;

    // Sem quadro-chave o decodificador do outro lado não tem por onde começar:
    // ele fica recebendo fatia P que depende de um quadro que nunca chegou, e o
    // vídeo fica 0x0 para sempre. Descarta até vir um.
    if (d_->esperandoPrimeiraChave.load()) {
        if (!chave) return;
        d_->esperandoPrimeiraChave.store(false);
        info("primeiro quadro-chave enviado para {}", d_->par.substr(0, 8));
    }

    const int64_t primeiroTempoUs = d_->baseDeTempo(tempoUs);
    if (primeiroTempoUs == tempoUs) {
        // Uma vez so: confirma o formato do que sai do encoder em vez de supor.
        std::string inicio;
        for (size_t i = 0; i < 12 && i < tamanho; ++i) {
            char b[4];
            std::snprintf(b, sizeof(b), "%02X ", anexoB[i]);
            inicio += b;
        }
        info("primeiro quadro para {}: {} bytes, comeca com {}", d_->par.substr(0, 8), tamanho,
             inicio);
    }
    const double segundos = static_cast<double>(tempoUs - primeiroTempoUs) / 1'000'000.0;

    try {
        d_->empacotamento->timestamp =
            d_->empacotamento->startTimestamp +
            static_cast<uint32_t>(segundos * static_cast<double>(kRelogioVideo));

        if (d_->pacer) d_->pacer->ajustarDestinos(variosDestinos);
        d_->faixaVideo->send(reinterpret_cast<const std::byte*>(anexoB), tamanho);
        d_->pacotes.fetch_add(1, std::memory_order_relaxed);
        d_->bytes.fetch_add(tamanho, std::memory_order_relaxed);
    } catch (const std::exception&) {
        // Fila cheia ou conexão caindo. Descartar o quadro é a resposta certa
        // ao vivo: guardar só empilharia atraso.
    }
}

}  // namespace gl
