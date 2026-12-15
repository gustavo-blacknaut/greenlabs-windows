#pragma once

// Hospedagem local embutida (greenlabs-server.exe) + túnel público opcional
// (cloudflared.exe), gerenciados por Job Object do Windows para nunca deixar
// processos órfãos ao fechar o aplicativo.

#include <memory>
#include <string>

namespace gl {

class Hospedeiro {
public:
    struct Estado {
        bool servidorRodando = false;
        bool tunelRodando = false;
        bool baixandoTunel = false;
        int porta = 25640;
        std::string linkPublico;  // wss://xxxx.trycloudflare.com
        std::string ipLocal;      // ex: 192.168.1.10:25640
        std::string ipVpn;        // ex: 26.x.x.x:25640 (Radmin / Hamachi / Tailscale)
        std::string erro;
        bool temBinarioServidor = false;
        bool temCloudflared = false;
    };

    Hospedeiro();
    ~Hospedeiro();

    Hospedeiro(const Hospedeiro&) = delete;
    Hospedeiro& operator=(const Hospedeiro&) = delete;

    bool iniciar(int porta, bool modoSfu, bool abrirTunel, const std::string& senha = {});
    void parar();

    // Baixa cloudflared-windows-amd64.exe em segundo plano para %APPDATA%\GreenLabs\.
    void baixarCloudflaredAsync();

    void atualizarDisponibilidade();
    Estado estado() const;

private:
    struct Interno;
    std::unique_ptr<Interno> d_;
};

}  // namespace gl
