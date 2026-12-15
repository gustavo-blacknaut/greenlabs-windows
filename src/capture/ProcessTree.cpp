#include "capture/ProcessTree.h"

#include <windows.h>

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

#include "util/Log.h"

using Microsoft::WRL::ComPtr;

namespace gl {
namespace {

std::string paraMinusculoSemExe(const wchar_t* bruto) {
    std::string saida;
    saida.reserve(32);
    for (const wchar_t* p = bruto; *p; ++p) {
        saida.push_back(static_cast<char>(*p < 128 ? ::tolower(static_cast<int>(*p)) : '?'));
    }
    if (saida.size() > 4 && saida.compare(saida.size() - 4, 4, ".exe") == 0) {
        saida.resize(saida.size() - 4);
    }
    return saida;
}

std::wstring paraMinusculoW(const std::wstring& texto) {
    std::wstring saida;
    saida.reserve(texto.size());
    for (wchar_t ch : texto) {
        saida.push_back(static_cast<wchar_t>(::towlower(static_cast<wint_t>(ch))));
    }
    return saida;
}

std::wstring normalizarFiltroApp(const std::wstring& bruto) {
    std::wstring limpo;
    limpo.reserve(bruto.size());
    for (wchar_t ch : bruto) {
        if (!::iswspace(static_cast<wint_t>(ch))) {
            limpo.push_back(static_cast<wchar_t>(::towlower(static_cast<wint_t>(ch))));
        }
    }
    if (limpo.size() > 4 && limpo.compare(limpo.size() - 4, 4, L".exe") == 0) {
        limpo.resize(limpo.size() - 4);
    }
    return limpo;
}

struct DetalhesProcesso {
    std::wstring fullPath;
    uint64_t tempoCriacao = 0;
};

DetalhesProcesso consultarDetalhesProcesso(uint32_t pid) {
    DetalhesProcesso det;
    if (pid == 0) return det;

    HANDLE hProc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return det;

    wchar_t buf[1024];
    DWORD tam = static_cast<DWORD>(std::size(buf));
    if (::QueryFullProcessImageNameW(hProc, 0, buf, &tam) && tam > 0) {
        det.fullPath.assign(buf, tam);
    }

    FILETIME criacao{}, saida{}, kernel{}, usuario{};
    if (::GetProcessTimes(hProc, &criacao, &saida, &kernel, &usuario)) {
        ULARGE_INTEGER uli{};
        uli.LowPart = criacao.dwLowDateTime;
        uli.HighPart = criacao.dwHighDateTime;
        det.tempoCriacao = uli.QuadPart;
    }

    ::CloseHandle(hProc);
    return det;
}

}  // namespace

std::wstring caminhoCompletoDoProcesso(uint32_t pid) {
    return consultarDetalhesProcesso(pid).fullPath;
}

bool ehProcessoGreenLabs(uint32_t pid, const std::wstring& exeName, const std::wstring& fullPath) {
    if (pid != 0 && pid == static_cast<uint32_t>(::GetCurrentProcessId())) {
        return true;
    }

    if (!exeName.empty()) {
        const std::wstring exeLower = paraMinusculoW(exeName);
        if (exeLower.find(L"greenlabs") != std::wstring::npos) {
            return true;
        }
    }

    if (!fullPath.empty()) {
        const std::wstring pathLower = paraMinusculoW(fullPath);
        if (pathLower.find(L"greenlabs") != std::wstring::npos) {
            return true;
        }
    } else if (pid != 0) {
        const std::wstring consultado = caminhoCompletoDoProcesso(pid);
        if (!consultado.empty()) {
            const std::wstring pathLower = paraMinusculoW(consultado);
            if (pathLower.find(L"greenlabs") != std::wstring::npos) {
                return true;
            }
        }
    }

    return false;
}

bool ehProcessoGreenLabs(uint32_t pid) {
    if (pid == 0) return false;
    if (pid == static_cast<uint32_t>(::GetCurrentProcessId())) return true;

    const std::wstring caminho = caminhoCompletoDoProcesso(pid);
    if (!caminho.empty()) {
        const size_t pos = caminho.find_last_of(L"\\/");
        const std::wstring exe = (pos == std::wstring::npos) ? caminho : caminho.substr(pos + 1);
        return ehProcessoGreenLabs(pid, exe, caminho);
    }

    for (const auto& proc : listarProcessos()) {
        if (proc.pid == pid) {
            return ehProcessoGreenLabs(pid, proc.exeName, L"");
        }
    }
    return false;
}

std::vector<ProcessoNomeado> listarProcessos() {
    std::vector<ProcessoNomeado> lista;

    HANDLE foto = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (foto == INVALID_HANDLE_VALUE) {
        aviso("nao foi possivel listar processos: {}", ::GetLastError());
        return lista;
    }

    PROCESSENTRY32W entrada{};
    entrada.dwSize = sizeof(entrada);
    if (::Process32FirstW(foto, &entrada)) {
        do {
            lista.push_back(ProcessoNomeado{
                entrada.th32ProcessID,
                entrada.th32ParentProcessID,
                paraMinusculoSemExe(entrada.szExeFile),
                std::wstring(entrada.szExeFile),
            });
        } while (::Process32NextW(foto, &entrada));
    }
    ::CloseHandle(foto);
    return lista;
}

std::vector<SessaoAudioInfo> sessoesDeAudioAtivas() {
    std::vector<SessaoAudioInfo> resultado;

    ComPtr<IMMDeviceEnumerator> enumerador;
    HRESULT r = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_ALL, IID_PPV_ARGS(&enumerador));
    if (FAILED(r)) {
        aviso("MMDeviceEnumerator falhou: {}", hr(r));
        return resultado;
    }

    ComPtr<IMMDevice> saida;
    r = enumerador->GetDefaultAudioEndpoint(eRender, eConsole, &saida);
    if (FAILED(r)) return resultado;

    ComPtr<IAudioSessionManager2> gerente;
    r = saida->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &gerente);
    if (FAILED(r)) return resultado;

    ComPtr<IAudioSessionEnumerator> sessoes;
    if (FAILED(gerente->GetSessionEnumerator(&sessoes))) return resultado;

    int total = 0;
    if (FAILED(sessoes->GetCount(&total))) return resultado;

    std::unordered_map<uint32_t, bool> porPid;
    porPid.reserve(static_cast<size_t>((std::max)(0, total)));

    for (int i = 0; i < total; ++i) {
        ComPtr<IAudioSessionControl> controle;
        if (FAILED(sessoes->GetSession(i, &controle))) continue;

        AudioSessionState estado = AudioSessionStateInactive;
        if (SUCCEEDED(controle->GetState(&estado)) && estado == AudioSessionStateExpired) {
            continue;
        }

        ComPtr<IAudioSessionControl2> controle2;
        if (FAILED(controle.As(&controle2))) continue;

        DWORD pid = 0;
        if (FAILED(controle2->GetProcessId(&pid)) || pid == 0) continue;

        const bool ativa = (estado == AudioSessionStateActive);
        auto it = porPid.find(pid);
        if (it == porPid.end()) {
            porPid.emplace(pid, ativa);
        } else if (ativa) {
            it->second = true;
        }
    }

    resultado.reserve(porPid.size());
    for (const auto& [pid, ativa] : porPid) {
        resultado.push_back(SessaoAudioInfo{pid, ativa});
    }
    return resultado;
}

std::vector<uint32_t> pidsComSessaoDeAudio() {
    const auto sessoes = sessoesDeAudioAtivas();
    std::vector<uint32_t> pids;
    pids.reserve(sessoes.size());
    for (const auto& s : sessoes) {
        pids.push_back(s.pid);
    }
    return pids;
}

std::vector<RaizAudioPermitida> resolverRaizesAudioPermitidas(
    const std::vector<std::wstring>& appsExcluidos) {
    const auto sessoes = sessoesDeAudioAtivas();
    if (sessoes.empty()) return {};

    std::vector<std::wstring> excluidosNorm;
    excluidosNorm.reserve(appsExcluidos.size());
    for (const auto& item : appsExcluidos) {
        const std::wstring norm = normalizarFiltroApp(item);
        if (!norm.empty()) excluidosNorm.push_back(norm);
    }

    const auto processos = listarProcessos();
    std::unordered_map<uint32_t, const ProcessoNomeado*> porPid;
    std::unordered_map<uint32_t, DetalhesProcesso> detalhes;
    porPid.reserve(processos.size());
    detalhes.reserve(processos.size());

    for (const auto& p : processos) {
        porPid[p.pid] = &p;
        detalhes.emplace(p.pid, consultarDetalhesProcesso(p.pid));
    }

    // Constroi mapa de pais validando tempo de criacao para evitar falsos elos
    // quando o Windows reutiliza um PID de processo ja encerrado.
    std::unordered_map<uint32_t, uint32_t> pais;
    pais.reserve(processos.size());
    for (const auto& p : processos) {
        if (p.ppid == 0 || p.ppid == p.pid) continue;
        if (!porPid.count(p.ppid)) continue;
        const uint64_t tFilho = detalhes[p.pid].tempoCriacao;
        const uint64_t tPai = detalhes[p.ppid].tempoCriacao;
        if (tFilho != 0 && tPai != 0 && tPai > tFilho) continue;
        pais[p.pid] = p.ppid;
    }

    // 1) Marca todos os processos diretamente bloqueados:
    //    - QUALQUER processo GreenLabs (incondicional)
    //    - qualquer processo que case com appsExcluidos
    std::unordered_set<uint32_t> bloqueados;
    for (const auto& p : processos) {
        const auto& det = detalhes[p.pid];
        if (ehProcessoGreenLabs(p.pid, p.exeName, det.fullPath)) {
            bloqueados.insert(p.pid);
            continue;
        }
        if (!excluidosNorm.empty()) {
            const std::wstring exeSemExt = normalizarFiltroApp(p.exeName);
            const std::wstring exeLower = paraMinusculoW(p.exeName);
            for (const auto& alvo : excluidosNorm) {
                if (exeSemExt.find(alvo) != std::wstring::npos ||
                    exeLower.find(alvo) != std::wstring::npos) {
                    bloqueados.insert(p.pid);
                    break;
                }
            }
        }
    }

    // 2) Propaga bloqueio para todos os descendentes de processos bloqueados
    //    (ex.: subprocessos de audio/render/helper filhos do Discord ou GreenLabs).
    for (const auto& p : processos) {
        if (bloqueados.count(p.pid)) continue;
        uint32_t atual = p.pid;
        std::unordered_set<uint32_t> visitados;
        while (visitados.insert(atual).second) {
            auto it = pais.find(atual);
            if (it == pais.end()) break;
            atual = it->second;
            if (bloqueados.count(atual)) {
                bloqueados.insert(p.pid);
                break;
            }
        }
    }

    // 3) Marca ancestrais estritos de qualquer processo bloqueado.
    //    Nunca podemos incluir a arvore de um ancestral que tenha filho bloqueado
    //    (ex.: explorer.exe que abriu Discord ou GreenLabs), senao o modo INCLUDE
    //    por arvore puxaria o processo bloqueado junto!
    std::unordered_set<uint32_t> temDescendenteBloqueado;
    for (uint32_t bpid : bloqueados) {
        uint32_t atual = bpid;
        std::unordered_set<uint32_t> visitados;
        while (visitados.insert(atual).second) {
            auto it = pais.find(atual);
            if (it == pais.end()) break;
            atual = it->second;
            temDescendenteBloqueado.insert(atual);
        }
    }

    // 4) Para cada sessao de audio permitida, sobe ate a raiz de mesmo executavel
    //    sem nunca entrar em processos bloqueados ou com descendentes bloqueados.
    std::unordered_map<uint32_t, RaizAudioPermitida> candidatos;
    for (const auto& s : sessoes) {
        auto itProc = porPid.find(s.pid);
        if (itProc == porPid.end()) continue;
        if (bloqueados.count(s.pid) || temDescendenteBloqueado.count(s.pid)) continue;

        uint32_t raiz = s.pid;
        const std::string& nomeBase = itProc->second->nome;
        std::unordered_set<uint32_t> visitados;
        while (visitados.insert(raiz).second) {
            auto itPai = pais.find(raiz);
            if (itPai == pais.end()) break;
            const uint32_t pai = itPai->second;
            if (bloqueados.count(pai) || temDescendenteBloqueado.count(pai)) break;
            auto itProcPai = porPid.find(pai);
            if (itProcPai == porPid.end()) break;
            if (itProcPai->second->nome != nomeBase) break;
            raiz = pai;
        }

        auto itCand = candidatos.find(raiz);
        if (itCand == candidatos.end()) {
            candidatos.emplace(raiz, RaizAudioPermitida{raiz, porPid[raiz]->nome, s.ativa});
        } else if (s.ativa) {
            itCand->second.ativa = true;
        }
    }

    // 5) Deduplica pares ancestral/descendente com nomes diferentes (ex.: launcher +
    //    jogo) para nao capturar o filho duas vezes (eco / volume dobrado).
    std::unordered_set<uint32_t> redundantes;
    for (const auto& [pid, infoCand] : candidatos) {
        uint32_t atual = pid;
        std::unordered_set<uint32_t> visitados;
        while (visitados.insert(atual).second) {
            auto itPai = pais.find(atual);
            if (itPai == pais.end()) break;
            atual = itPai->second;
            auto itAnc = candidatos.find(atual);
            if (itAnc != candidatos.end()) {
                if (infoCand.ativa) itAnc->second.ativa = true;
                redundantes.insert(pid);
                break;
            }
        }
    }

    std::vector<RaizAudioPermitida> raizes;
    raizes.reserve(candidatos.size());
    for (const auto& [pid, infoCand] : candidatos) {
        if (redundantes.count(pid)) continue;
        raizes.push_back(infoCand);
    }

    // Prioriza sessoes ativas (tocando agora) e mantem ordenacao estavel por PID.
    std::sort(raizes.begin(), raizes.end(),
              [](const RaizAudioPermitida& a, const RaizAudioPermitida& b) {
                  if (a.ativa != b.ativa) return a.ativa > b.ativa;
                  return a.pid < b.pid;
              });

    constexpr size_t kMaxSessoesSimultaneas = 24;
    if (raizes.size() > kMaxSessoesSimultaneas) {
        raizes.resize(kMaxSessoesSimultaneas);
    }
    return raizes;
}

uint32_t acharRaizParaExcluir(const std::vector<std::string>& nomes) {
    const auto processos = listarProcessos();

    std::unordered_set<uint32_t> casaram;
    std::unordered_map<uint32_t, uint32_t> pais;
    pais.reserve(processos.size());

    for (const auto& proc : processos) {
        pais[proc.pid] = proc.ppid;
        if (ehProcessoGreenLabs(proc.pid, proc.exeName, caminhoCompletoDoProcesso(proc.pid))) {
            continue;
        }
        for (const auto& alvo : nomes) {
            if (!alvo.empty() && proc.nome.find(alvo) != std::string::npos) {
                casaram.insert(proc.pid);
                break;
            }
        }
    }
    if (casaram.empty()) return 0;

    // Prefere o processo que realmente tem sessao de audio: num app com varios
    // processos, e ele que esta tocando.
    uint32_t semente = 0;
    for (uint32_t pid : pidsComSessaoDeAudio()) {
        if (casaram.count(pid)) {
            semente = pid;
            break;
        }
    }
    if (semente == 0) semente = *casaram.begin();

    uint32_t raiz = semente;
    std::unordered_set<uint32_t> visitados;
    while (visitados.insert(raiz).second) {
        auto achou = pais.find(raiz);
        if (achou == pais.end()) break;
        const uint32_t pai = achou->second;
        if (!casaram.count(pai)) break;
        raiz = pai;
    }

    info("[process-tree] sessao de audio pid {} ({}) -> raiz da arvore {} ({})",
         semente, nomeDoProcesso(semente), raiz, nomeDoProcesso(raiz));
    return raiz;
}

std::string nomeDoProcesso(uint32_t pid) {
    for (const auto& proc : listarProcessos()) {
        if (proc.pid == pid) return proc.nome;
    }
    return "?";
}

std::vector<std::string> listarAppsEmExecucao() {
    static const std::unordered_set<std::string> kIgnorar = {
        "", "[system process]", "system", "registry", "smss", "csrss", "wininit",
        "services", "lsass", "svchost", "fontdrvhost", "winlogon", "dwm", "conhost",
        "sihost", "taskhostw", "explorer", "ctfmon", "runtimebroker", "searchhost",
        "searchindexer", "shellexperiencehost", "startmenuexperiencehost",
        "textinputhost", "dllhost", "spoolsv", "audiodg", "wmiprvse", "msmpeng",
        "securityhealthservice", "securityhealthsystray", "memory compression",
        "applicationframehost", "systemsettings", "widgetservice", "widgets",
        "phoneexperiencehost", "lockapp", "smartscreen", "backgroundtaskhost",
        "compattelrunner", "trustedinstaller", "tiworker", "mousocoreworker",
        "nvcontainer", "nvdisplay.container", "amdrsserv", "radeonsoftware",
        "greenlabs", "greenlabs-probe", "greenlabs-sinal", "greenlabs-server",
    };

    const auto processos = listarProcessos();
    const auto audioPidsVec = pidsComSessaoDeAudio();
    std::unordered_set<uint32_t> audioPids(audioPidsVec.begin(), audioPidsVec.end());

    // Pre-filtra todos os processos GreenLabs (incluindo portavel, Desktop, Electron, etc.).
    std::unordered_set<uint32_t> pidsGreenLabs;
    for (const auto& p : processos) {
        if (ehProcessoGreenLabs(p.pid, p.exeName, caminhoCompletoDoProcesso(p.pid))) {
            pidsGreenLabs.insert(p.pid);
        }
    }

    std::vector<std::string> comAudio;
    std::vector<std::string> outros;
    std::unordered_set<std::string> vistos;

    for (const auto& p : processos) {
        if (kIgnorar.count(p.nome) > 0) continue;
        if (pidsGreenLabs.count(p.pid) > 0) continue;
        if (audioPids.count(p.pid) > 0) {
            if (vistos.insert(p.nome).second) comAudio.push_back(p.nome);
        }
    }
    for (const auto& p : processos) {
        if (kIgnorar.count(p.nome) > 0) continue;
        if (pidsGreenLabs.count(p.pid) > 0) continue;
        if (vistos.insert(p.nome).second) outros.push_back(p.nome);
    }

    std::sort(comAudio.begin(), comAudio.end());
    std::sort(outros.begin(), outros.end());

    std::vector<std::string> resultado;
    resultado.reserve(20);
    for (const auto& s : comAudio) {
        if (resultado.size() >= 18) break;
        resultado.push_back(s);
    }
    for (const auto& s : outros) {
        if (resultado.size() >= 18) break;
        resultado.push_back(s);
    }
    return resultado;
}

}  // namespace gl
