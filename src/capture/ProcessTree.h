#pragma once

// Descoberta de processos e resolucao de arvores para filtragem de audio.
//
// O WASAPI Process Loopback aceita apenas UM TargetProcessId por instancia de
// IAudioClient. Para bloquear simultaneamente QUALQUER instancia do GreenLabs
// (GreenLabs.exe, portavel, Electron/Desktop, etc.) E todos os aplicativos da
// lista de exclusao (Discord, TeamSpeak, etc.), enumeramos as sessoes de audio
// ativas e resolvemos apenas as raizes de processos permitidas para o mixer
// multi-sessao em modo INCLUDE.

#include <cstdint>
#include <string>
#include <vector>

namespace gl {

struct ProcessoNomeado {
    uint32_t pid = 0;
    uint32_t ppid = 0;
    std::string nome;     // minusculo, sem .exe
    std::wstring exeName; // nome original do executavel (szExeFile)
};

struct SessaoAudioInfo {
    uint32_t pid = 0;
    bool ativa = false;  // true = AudioSessionStateActive, false = Inactive
};

struct RaizAudioPermitida {
    uint32_t pid = 0;
    std::string nome;
    bool ativa = false;
};

// Uma passada so do Toolhelp32 devolve pid, ppid e nome do executavel.
std::vector<ProcessoNomeado> listarProcessos();

// Caminho completo do executavel via QueryFullProcessImageNameW (vazio se inacessivel).
std::wstring caminhoCompletoDoProcesso(uint32_t pid);

// Predicado incondicional: retorna true para QUALQUER instancia do GreenLabs:
// - pid == GetCurrentProcessId()
// - exeName (minusculo) contem "greenlabs"
// - fullPath (minusculo) contem "greenlabs" (ex.: electron.exe em greenlabs-desktop)
bool ehProcessoGreenLabs(uint32_t pid, const std::wstring& exeName, const std::wstring& fullPath);

// Sobrecarga de conveniencia que consulta exeName e caminho completo do PID.
bool ehProcessoGreenLabs(uint32_t pid);

// PIDs que tem sessao de audio viva no dispositivo de saida padrao.
std::vector<uint32_t> pidsComSessaoDeAudio();

// Sessoes de audio vivas (Active e Inactive, ignorando Expired e PID 0) no
// dispositivo de saida padrao (eRender, eConsole).
std::vector<SessaoAudioInfo> sessoesDeAudioAtivas();

// Resolve as raizes de arvores de processos permitidas para o mixer INCLUDE:
// - Ignora PID 0 e processos encerrados
// - Bloqueia incondicionalmente qualquer processo GreenLabs e seus descendentes
// - Bloqueia qualquer processo cujo nome ou ancestral case com appsExcluidos
// - Nunca sobe para ancestrais que tenham descendentes bloqueados (ex.: explorer.exe)
// - Deduplica ancestrais/filhos para evitar captura duplicada (eco/2x volume)
std::vector<RaizAudioPermitida> resolverRaizesAudioPermitidas(
    const std::vector<std::wstring>& appsExcluidos);

// Devolve a raiz da arvore de processos de um app (usado no modo "So um programa"),
// ou 0 se nenhum dos nomes estiver rodando (nunca retorna um processo GreenLabs).
uint32_t acharRaizParaExcluir(const std::vector<std::string>& nomes);

// Nome do processo, ou "?" se ele ja morreu. So para log.
std::string nomeDoProcesso(uint32_t pid);

// Lista aplicativos relevantes em execucao (com sessao de audio primeiro,
// sem processos internos do Windows e SEM nenhum processo GreenLabs),
// em minusculo e sem ".exe".
std::vector<std::string> listarAppsEmExecucao();

}  // namespace gl
