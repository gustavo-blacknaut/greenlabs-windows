#pragma once

// O que fica guardado entre uma execução e outra.
//
// Vai para %APPDATA%\GreenLabs\config.json - ninguém quer digitar o endereço do
// servidor toda vez que abre o aplicativo. Só preferências: nada de senha,
// nada de identificador, porque o GreenLabs não tem conta.

#include <cstdint>
#include <string>
#include <vector>

namespace gl {

struct Config {
    std::string servidor;
    std::string sala = "call1";
    std::string nome;
    int qualidade = 4;  // índice na tabela de qualidades (4 = 1080p 30fps)
    int monitor = 0;

    // Transmitir o som do sistema junto com a tela. Ligado é o padrão, porque
    // é o motivo de o GreenLabs existir; desligado serve a quem só quer
    // mostrar a tela - e gasta menos banda e menos máquina.
    bool audio = true;

    // Exclusão de aplicativos na captura de áudio WASAPI (ex.: Discord).
    bool excluirApps = true;
    // false = Tudo menos lista (padrão: Discord), true = Só um programa
    bool modoWhitelistAudio = false;
    std::string appAudioUnico;
    std::vector<std::string> appsExcluidos = {
        "discord", "discordptb", "discordcanary", "discorddevelopment"};

    // Volume do que CHEGA da chamada, de 0 a 100. Nao mexe no volume do
    // Windows: abaixa so a chamada, deixando jogo e musica como estao.
    int volume = 100;

    // As telas que vao na transmissao, por indice de monitor. Vazia significa
    // so as cameras - "so a camera" nao e um modo separado.
    std::vector<int> telas;

    // As cameras que vao na transmissao, pelo caminho do dispositivo.
    std::vector<std::string> cameras;

    // Em quantos quadros o palco se divide: 1, 2 ou 4.
    int divisoes = 1;

    struct ServidorSalvo {
        std::string endereco;
        std::string sala = "call1";
        std::string apelido;
        bool padrao = false;
    };

    // Servidores salvos (com sala, apelido opcional e estrela de padrão).
    std::vector<ServidorSalvo> servidoresSalvos;

    // Lista legada de endereços (mantida sincronizada para compatibilidade).
    std::vector<std::string> servidores;

    // Põe um servidor no topo da lista, sem repetir. Guarda no máximo dez.
    void lembrarServidor(const std::string& endereco, const std::string& salaAtual = "call1",
                         const std::string& apelidoAtual = {});
    void definirServidorPadrao(size_t indice);

    // Devolve o padrão quando o arquivo não existe ou está corrompido: perder a
    // preferência é chato, travar a abertura do aplicativo é pior.
    static Config carregar();
    void salvar() const;

    static std::string caminho();
};

}  // namespace gl
