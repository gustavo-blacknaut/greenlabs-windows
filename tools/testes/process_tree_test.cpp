#include "capture/AudioCapture.h"
#include "capture/ProcessTree.h"

#include <windows.h>
#include <objbase.h>

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void verificar(bool condicao, const char* msg) {
    if (!condicao) {
        std::cerr << "Falha no teste de ProcessTree/AudioCapture: " << msg << "\n";
        std::exit(1);
    }
}

}  // namespace

int main() {
    const HRESULT comInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const uint32_t meuPid = static_cast<uint32_t>(::GetCurrentProcessId());
    constexpr uint32_t kPidFalso = 0x7FFFFFFEu;

    // 1) Proprio PID sempre bloqueado, independente do nome/caminho.
    verificar(gl::ehProcessoGreenLabs(meuPid, L"notepad.exe", L"C:\\Windows\\notepad.exe"),
              "proprio PID deve ser bloqueado");
    verificar(gl::ehProcessoGreenLabs(meuPid),
              "sobrecarga por PID deve bloquear proprio PID");

    // 2) Qualquer executavel contendo "greenlabs" (case-insensitive) deve ser bloqueado.
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"GreenLabs.exe", L"C:\\Apps\\GreenLabs.exe"),
              "GreenLabs.exe");
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"GreenLabs-Windows-Portable.exe", L""),
              "GreenLabs-Windows-Portable.exe");
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"GreenLabs-Desktop-Portable.exe", L""),
              "GreenLabs-Desktop-Portable.exe");
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"GreenLabs-Desktop.exe", L""),
              "GreenLabs-Desktop.exe");
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"GreenLabs-Setup-2.0.0.exe", L""),
              "GreenLabs-Setup*.exe");
    verificar(gl::ehProcessoGreenLabs(kPidFalso, L"greenlabs-signaling.exe", L""),
              "greenlabs-signaling.exe");

    // 3) Electron rodando dentro de uma pasta greenlabs-desktop deve ser bloqueado via fullPath.
    verificar(gl::ehProcessoGreenLabs(
                  kPidFalso, L"electron.exe",
                  L"C:\\Users\\gustavo\\Desktop\\greenlabs-desktop\\node_modules\\electron\\dist\\electron.exe"),
              "electron.exe em diretorio greenlabs-desktop");
    verificar(gl::ehProcessoGreenLabs(
                  kPidFalso, L"node.exe",
                  L"D:\\Projetos\\GREENLABS\\server\\node.exe"),
              "caminho contendo GREENLABS em maiusculas");

    // 4) Aplicativos normais NAO devem ser marcados como GreenLabs.
    verificar(!gl::ehProcessoGreenLabs(kPidFalso, L"chrome.exe",
                                       L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"),
              "chrome.exe nao e GreenLabs");
    verificar(!gl::ehProcessoGreenLabs(kPidFalso, L"Spotify.exe",
                                       L"C:\\Users\\gustavo\\AppData\\Roaming\\Spotify\\Spotify.exe"),
              "Spotify.exe nao e GreenLabs");
    verificar(!gl::ehProcessoGreenLabs(kPidFalso, L"electron.exe",
                                       L"C:\\Apps\\OutroApp\\electron.exe"),
              "electron.exe fora de greenlabs nao e GreenLabs");
    verificar(!gl::ehProcessoGreenLabs(kPidFalso, L"Discord.exe",
                                       L"C:\\Users\\gustavo\\AppData\\Local\\Discord\\Discord.exe"),
              "Discord.exe nao e GreenLabs");

    // 5) listarAppsEmExecucao() nunca deve listar nenhum processo GreenLabs.
    for (const auto& app : gl::listarAppsEmExecucao()) {
        verificar(app.find("greenlabs") == std::string::npos,
                  "listarAppsEmExecucao nao deve conter greenlabs");
    }

    // 6) resolverRaizesAudioPermitidas() nunca deve incluir qualquer processo GreenLabs.
    for (const auto& raiz : gl::resolverRaizesAudioPermitidas({L"discord"})) {
        verificar(!gl::ehProcessoGreenLabs(raiz.pid),
                  "resolverRaizesAudioPermitidas nao deve incluir GreenLabs");
    }

    // 7) AudioCapture::iniciarIncluindo deve recusar o proprio processo (GreenLabs).
    gl::AudioCapture cap;
    const bool iniciouProprio =
        cap.iniciarIncluindo(meuPid, [](const float*, uint32_t) {});
    verificar(!iniciouProprio, "iniciarIncluindo deve recusar processo GreenLabs");

    if (SUCCEEDED(comInit)) ::CoUninitialize();
    std::cout << "ProcessTree/AudioCapture: bloqueio incondicional de GreenLabs OK\n";
    return 0;
}
