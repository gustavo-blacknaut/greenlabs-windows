#include "network/Hospedeiro.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iphlpapi.h>
#include <shlobj.h>
#include <urlmon.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "util/Log.h"

namespace gl {
namespace {

std::wstring pastaExe() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0) return {};
    std::wstring s(buf, n);
    const size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : s.substr(0, pos);
}

std::wstring pastaAppData() {
    PWSTR bruto = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &bruto))) return {};
    std::wstring s(bruto);
    ::CoTaskMemFree(bruto);
    s += L"\\GreenLabs";
    ::CreateDirectoryW(s.c_str(), nullptr);
    return s;
}

bool arquivoExiste(const std::wstring& caminho) {
    if (caminho.empty()) return false;
    const DWORD attr = ::GetFileAttributesW(caminho.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring acharBinarioServidor() {
    const std::wstring dirExe = pastaExe();
    const std::wstring dirApp = pastaAppData();
    const std::vector<std::wstring> candidatos = {
        dirExe + L"\\greenlabs-server.exe",
        dirExe + L"\\server\\greenlabs-server.exe",
        dirApp + L"\\greenlabs-server.exe",
        dirExe + L"\\greenlabs-signaling.exe",
        dirExe + L"\\server\\greenlabs-signaling.exe",
        dirApp + L"\\greenlabs-signaling.exe",
    };
    for (const auto& c : candidatos) {
        if (arquivoExiste(c)) return c;
    }
    return {};
}

std::wstring acharCloudflared() {
    const std::wstring dirExe = pastaExe();
    const std::wstring dirApp = pastaAppData();
    if (arquivoExiste(dirApp + L"\\cloudflared.exe")) return dirApp + L"\\cloudflared.exe";
    if (arquivoExiste(dirExe + L"\\cloudflared.exe")) return dirExe + L"\\cloudflared.exe";

    wchar_t achado[MAX_PATH]{};
    if (::SearchPathW(nullptr, L"cloudflared.exe", nullptr, MAX_PATH, achado, nullptr) > 0) {
        return achado;
    }
    return {};
}

void detectarIpsLocais(int porta, std::string& ipLocal, std::string& ipVpn) {
    ipLocal.clear();
    ipVpn.clear();

    ULONG tam = 16384;
    std::vector<uint8_t> buf(tam);
    ULONG rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                                   GAA_FLAG_SKIP_DNS_SERVER,
                                      nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
                                      &tam);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(tam);
        rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                                 GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
                                    &tam);
    }
    if (rc != NO_ERROR) return;

    const std::string sufixo = ":" + std::to_string(porta);
    for (auto* ad = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); ad; ad = ad->Next) {
        if (ad->OperStatus != IfOperStatusUp) continue;
        if (ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        std::wstring desc = ad->Description ? ad->Description : L"";
        for (auto& ch : desc) ch = static_cast<wchar_t>(::towlower(ch));
        const bool ehVpnNome = desc.find(L"radmin") != std::wstring::npos ||
                               desc.find(L"hamachi") != std::wstring::npos ||
                               desc.find(L"tailscale") != std::wstring::npos ||
                               desc.find(L"zerotier") != std::wstring::npos ||
                               desc.find(L"wireguard") != std::wstring::npos;

        for (auto* ua = ad->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            char txt[INET_ADDRSTRLEN]{};
            if (!::inet_ntop(AF_INET, &sin->sin_addr, txt, sizeof(txt))) continue;
            const std::string ip(txt);
            if (ip.rfind("127.", 0) == 0 || ip.rfind("169.254.", 0) == 0) continue;

            const bool ehVpnIp = ehVpnNome || ip.rfind("26.", 0) == 0 ||
                                 ip.rfind("25.", 0) == 0 || ip.rfind("100.", 0) == 0;
            if (ehVpnIp && ipVpn.empty()) {
                ipVpn = ip + sufixo;
            } else if (!ehVpnIp && ipLocal.empty()) {
                ipLocal = ip + sufixo;
            }
        }
    }
}

std::wstring utf8ParaW(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 1 ? static_cast<size_t>(n - 1) : 0, L'\0');
    if (n > 1) ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::vector<wchar_t> ambienteServidor(const std::string& senha) {
    const std::wstring chave = L"GREENLABS_SERVER_PASSWORD=";
    const auto valor = utf8ParaW(senha);
    if (!senha.empty() && (valor.empty() || senha.find('\0') != std::string::npos)) return {};

    auto* original = ::GetEnvironmentStringsW();
    if (!original) return {};
    std::unique_ptr<wchar_t, decltype(&::FreeEnvironmentStringsW)> liberar(original, ::FreeEnvironmentStringsW);
    std::vector<wchar_t> bloco;
    const auto entrada = chave + valor;
    bool inserir = !valor.empty();
    for (auto* item = original; *item; item += wcslen(item) + 1) {
        const int ordem = _wcsnicmp(item, chave.c_str(), chave.size());
        if (ordem == 0) continue;
        if (inserir && ordem > 0) {
            bloco.insert(bloco.end(), entrada.c_str(), entrada.c_str() + entrada.size() + 1);
            inserir = false;
        }
        bloco.insert(bloco.end(), item, item + wcslen(item) + 1);
    }
    if (inserir) {
        bloco.insert(bloco.end(), entrada.c_str(), entrada.c_str() + entrada.size() + 1);
    }
    bloco.push_back(0);
    return bloco;
}

std::string extrairUrlTryCloudflare(const std::string& texto) {
    const std::string marcador = "https://";
    size_t pos = texto.find(marcador);
    while (pos != std::string::npos) {
        size_t fim = pos + marcador.size();
        while (fim < texto.size()) {
            const char c = texto[fim];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '.') {
                ++fim;
            } else {
                break;
            }
        }
        const std::string cand = texto.substr(pos, fim - pos);
        if (cand.find(".trycloudflare.com") != std::string::npos) {
            return "wss://" + cand.substr(marcador.size());
        }
        pos = texto.find(marcador, fim);
    }
    return {};
}

}  // namespace

struct Hospedeiro::Interno {
    mutable std::mutex trava;
    Estado est;

    HANDLE job = nullptr;
    HANDLE procServidor = nullptr;
    HANDLE procTunel = nullptr;
    HANDLE pipeLeituraTunel = nullptr;

    std::atomic<bool> lendoTunel{false};
    std::thread threadTunel;
    std::thread threadDownload;

    void garantirJob() {
        if (job) return;
        job = ::CreateJobObjectW(nullptr, nullptr);
        if (!job) return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION infoJob{};
        infoJob.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &infoJob, sizeof(infoJob));
    }

    void fecharProcessos() {
        lendoTunel.store(false);
        if (procTunel) {
            ::TerminateProcess(procTunel, 0);
            ::CloseHandle(procTunel);
            procTunel = nullptr;
        }
        if (procServidor) {
            ::TerminateProcess(procServidor, 0);
            ::CloseHandle(procServidor);
            procServidor = nullptr;
        }
        if (job) {
            ::CloseHandle(job);
            job = nullptr;
        }
        if (threadTunel.joinable()) threadTunel.join();
        if (pipeLeituraTunel) {
            ::CloseHandle(pipeLeituraTunel);
            pipeLeituraTunel = nullptr;
        }
    }
};

Hospedeiro::Hospedeiro() : d_(std::make_unique<Interno>()) {
    atualizarDisponibilidade();
}

Hospedeiro::~Hospedeiro() {
    parar();
    if (d_->threadDownload.joinable()) d_->threadDownload.join();
}

void Hospedeiro::atualizarDisponibilidade() {
    const bool temSrv = !acharBinarioServidor().empty();
    const bool temCf = !acharCloudflared().empty();
    std::lock_guard t(d_->trava);
    d_->est.temBinarioServidor = temSrv;
    d_->est.temCloudflared = temCf;
}

Hospedeiro::Estado Hospedeiro::estado() const {
    std::lock_guard t(d_->trava);
    return d_->est;
}

bool Hospedeiro::iniciar(int porta, bool modoSfu, bool abrirTunel, const std::string& senha) {
    parar();
    if (porta < 1024 || porta > 65535) porta = 25640;

    const std::wstring binSrv = acharBinarioServidor();
    if (binSrv.empty()) {
        std::lock_guard t(d_->trava);
        d_->est.temBinarioServidor = false;
        d_->est.erro = "Arquivo greenlabs-server.exe nao encontrado na pasta do aplicativo.";
        return false;
    }

    d_->garantirJob();

    // Monta linha de comando: "greenlabs-server.exe" --port <porta> [--sfu]
    std::wstring cmd = L"\"" + binSrv + L"\" --port " + std::to_wstring(porta);
    if (modoSfu) cmd += L" --sfu";

    auto ambiente = ambienteServidor(senha);
    if (ambiente.empty()) {
        std::lock_guard t(d_->trava);
        d_->est.erro = "Nao foi possivel preparar o ambiente do servidor.";
        return false;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    const BOOL okSrv = ::CreateProcessW(
        nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        ambiente.data(), nullptr, &si, &pi);
    if (!okSrv) {
        std::lock_guard t(d_->trava);
        d_->est.erro = "Nao foi possivel iniciar o servidor local.";
        erro("hospedeiro: CreateProcessW(servidor) falhou: {}", ::GetLastError());
        return false;
    }

    if (d_->job) ::AssignProcessToJobObject(d_->job, pi.hProcess);
    ::CloseHandle(pi.hThread);
    d_->procServidor = pi.hProcess;

    std::string ipLocal, ipVpn;
    detectarIpsLocais(porta, ipLocal, ipVpn);

    {
        std::lock_guard t(d_->trava);
        d_->est.servidorRodando = true;
        d_->est.tunelRodando = false;
        d_->est.porta = porta;
        d_->est.linkPublico.clear();
        d_->est.ipLocal = ipLocal;
        d_->est.ipVpn = ipVpn;
        d_->est.erro.clear();
        d_->est.temBinarioServidor = true;
        d_->est.temCloudflared = !acharCloudflared().empty();
    }
    info("hospedeiro: servidor local iniciado na porta {}", porta);

    if (abrirTunel) {
        const std::wstring binCf = acharCloudflared();
        if (!binCf.empty()) {
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE hRead = nullptr, hWrite = nullptr;
            if (::CreatePipe(&hRead, &hWrite, &sa, 0)) {
                ::SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

                STARTUPINFOW siCf{};
                siCf.cb = sizeof(siCf);
                siCf.dwFlags = STARTF_USESTDHANDLES;
                siCf.hStdOutput = hWrite;
                siCf.hStdError = hWrite;
                siCf.hStdInput = nullptr;

                std::wstring cmdCf = L"\"" + binCf +
                                     L"\" tunnel --no-autoupdate --url http://127.0.0.1:" +
                                     std::to_wstring(porta);
                std::vector<wchar_t> cfBuf(cmdCf.begin(), cmdCf.end());
                cfBuf.push_back(L'\0');

                PROCESS_INFORMATION piCf{};
                const BOOL okCf = ::CreateProcessW(
                    nullptr, cfBuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                    nullptr, nullptr, &siCf, &piCf);
                ::CloseHandle(hWrite);

                if (okCf) {
                    if (d_->job) ::AssignProcessToJobObject(d_->job, piCf.hProcess);
                    ::CloseHandle(piCf.hThread);
                    d_->procTunel = piCf.hProcess;
                    d_->pipeLeituraTunel = hRead;
                    d_->lendoTunel.store(true);
                    {
                        std::lock_guard t(d_->trava);
                        d_->est.tunelRodando = true;
                    }
                    d_->threadTunel = std::thread([this, hRead]() {
                        bool linkEncontrado = false;
                        std::string acumulado;
                        char bloco[1024];
                        DWORD lidos = 0;
                        while (d_->lendoTunel.load() &&
                               ::ReadFile(hRead, bloco, sizeof(bloco) - 1, &lidos, nullptr) &&
                               lidos > 0) {
                            if (linkEncontrado) continue;
                            acumulado.append(bloco, lidos);
                            const std::string url = extrairUrlTryCloudflare(acumulado);
                            if (!url.empty()) {
                                std::lock_guard t(d_->trava);
                                d_->est.linkPublico = url;
                                info("hospedeiro: link publico pronto");
                                linkEncontrado = true;
                            }
                            if (acumulado.size() > 16384) {
                                acumulado.erase(0, acumulado.size() - 4096);
                            }
                        }
                    });
                } else {
                    ::CloseHandle(hRead);
                    aviso("hospedeiro: falha ao iniciar cloudflared ({})", ::GetLastError());
                }
            }
        }
    }
    return true;
}

void Hospedeiro::parar() {
    d_->fecharProcessos();
    std::lock_guard t(d_->trava);
    d_->est.servidorRodando = false;
    d_->est.tunelRodando = false;
    d_->est.linkPublico.clear();
}

void Hospedeiro::baixarCloudflaredAsync() {
    {
        std::lock_guard t(d_->trava);
        if (d_->est.baixandoTunel) return;
        d_->est.baixandoTunel = true;
        d_->est.erro.clear();
    }
    if (d_->threadDownload.joinable()) d_->threadDownload.join();

    d_->threadDownload = std::thread([this]() {
        const std::wstring destino = pastaAppData() + L"\\cloudflared.exe";
        const std::wstring temp = destino + L".tmp";
        const wchar_t* url =
            L"https://github.com/cloudflare/cloudflared/releases/latest/download/"
            L"cloudflared-windows-amd64.exe";

        const HRESULT hr = ::URLDownloadToFileW(nullptr, url, temp.c_str(), 0, nullptr);
        bool ok = false;
        if (SUCCEEDED(hr) && arquivoExiste(temp)) {
            ok = ::MoveFileExW(temp.c_str(), destino.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        } else {
            ::DeleteFileW(temp.c_str());
        }

        std::lock_guard t(d_->trava);
        d_->est.baixandoTunel = false;
        d_->est.temCloudflared = ok || !acharCloudflared().empty();
        if (!ok) {
            d_->est.erro = "Nao foi possivel baixar o tunel agora. Verifique sua internet.";
        }
    });
}

}  // namespace gl
