// Ditado da Siri e do Spotlight pelo reconhecimento de fala do próprio Windows.
// Uma frase por vez; as hipóteses chegam enquanto a pessoa fala e o resultado final vem após uma pausa.
// O reconhecimento online do Windows precisa estar habilitado (Privacidade e Segurança > Fala).
// Cada mensagem carrega a geração da escuta: callbacks atrasados de uma sessão parada são descartados.
#include "shell.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.SpeechRecognition.h>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>

#pragma comment(lib, "windowsapp.lib")

namespace sr = winrt::Windows::Media::SpeechRecognition;

namespace {
std::mutex g_mx;
winrt::Windows::Foundation::IAsyncOperation<sr::SpeechRecognitionResult> g_op{ nullptr };
std::atomic<int> g_gen{ 0 };
std::atomic<bool> g_ativa{ false };

void Manda(HWND to, UINT msg, int gen, voz::Tipo tipo, const std::wstring& s) {
    if (!to || gen != g_gen.load()) return;
    auto* evento = new voz::Evento{ gen, s };
    if (!PostMessageW(to, msg, (WPARAM)tipo, (LPARAM)evento)) delete evento;
}

// o idioma do WacOS entre os que o Windows reconhece (pt-BR, en-US...); vazio = o de fala do Windows
std::wstring IdiomaDeFala() {
    std::wstring codigo = idioma::kInfo[idioma::Current()].code;
    try {
        for (auto const& l : sr::SpeechRecognizer::SupportedTopicLanguages()) {
            std::wstring tag = l.LanguageTag().c_str();
            if (_wcsnicmp(tag.c_str(), codigo.c_str(), codigo.size()) == 0) return tag;
        }
    } catch (...) {}
    return L"";
}

void LimpaSessao(int gen) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (gen == g_gen.load()) {
        g_op = nullptr;
        g_ativa = false;
    }
}
}  // namespace

bool voz::Ouvindo() { return g_ativa.load(); }
bool voz::SessaoAtual(int geracao) { return geracao == g_gen.load(); }

void voz::Parar() {
    winrt::Windows::Foundation::IAsyncOperation<sr::SpeechRecognitionResult> op{ nullptr };
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ++g_gen;
        g_ativa = false;
        op = g_op;
        g_op = nullptr;
    }
    if (op) { try { op.Cancel(); } catch (...) {} }
}

void voz::Ouvir(HWND to, UINT msg) {
    Parar();
    const int gen = ++g_gen;
    g_ativa = true;
    try {
        std::thread([to, msg, gen] {
            bool apartment = false;
            try {
                // A inicialização COM também pode falhar; mantê-la no try evita terminar o Shell.
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                apartment = true;
                const std::wstring tag = IdiomaDeFala();
                sr::SpeechRecognizer rec = tag.empty() ? sr::SpeechRecognizer()
                    : sr::SpeechRecognizer(winrt::Windows::Globalization::Language(tag));
                rec.Timeouts().InitialSilenceTimeout(std::chrono::seconds(8));
                rec.Timeouts().EndSilenceTimeout(std::chrono::milliseconds(1100));
                // Sem uma restrição Dictation a compilação pode parecer bem-sucedida, mas a fala livre termina vazia.
                rec.Constraints().Append(sr::SpeechRecognitionTopicConstraint(sr::SpeechRecognitionScenario::Dictation, L"dictation"));
                rec.HypothesisGenerated([to, msg, gen](auto const&, sr::SpeechRecognitionHypothesisGeneratedEventArgs const& a) {
                    Manda(to, msg, gen, voz::V_PARCIAL, a.Hypothesis().Text().c_str());
                });

                auto compilado = rec.CompileConstraintsAsync().get();
                if (compilado.Status() != sr::SpeechRecognitionResultStatus::Success) {
                    Log(L"voz: não preparou o reconhecimento (%d, %ls)", (int)compilado.Status(), tag.c_str());
                    Manda(to, msg, gen, voz::V_ERRO,
                          Tr(L"Não consegui preparar o reconhecimento de fala do Windows neste idioma."));
                } else if (gen == g_gen.load()) {
                    Log(L"voz: ouvindo (%ls)", tag.empty() ? L"idioma de fala do Windows" : tag.c_str());
                    auto op = rec.RecognizeAsync();  // operação local: outra escuta nunca pode trocar o que este .get() aguarda
                    bool atual = false;
                    {
                        std::lock_guard<std::mutex> lk(g_mx);
                        if (gen == g_gen.load()) { g_op = op; atual = true; }
                    }
                    if (!atual) { try { op.Cancel(); } catch (...) {} }
                    else {
                        auto r = op.get();
                        const auto estado = r.Status();
                        std::wstring texto = r.Text().c_str();
                        Log(L"voz: %zu letras (estado %d)", texto.size(), (int)estado);
                        if (estado == sr::SpeechRecognitionResultStatus::Success && !texto.empty())
                            Manda(to, msg, gen, voz::V_FINAL, texto);
                        else
                            Manda(to, msg, gen, voz::V_ERRO,
                                  Tr(L"Não ouvi uma frase. Confira o microfone e o reconhecimento de fala online do Windows, depois tente de novo."));
                    }
                }
            } catch (winrt::hresult_canceled const&) {
                // a pessoa parou a escuta, fechou o painel ou iniciou outra sessão
            } catch (winrt::hresult_error const& e) {
                const unsigned hr = (unsigned)e.code();
                Log(L"voz: erro 0x%08X %ls", hr, e.message().c_str());
                if (hr == 0x80045509) {  // SPERR_SPEECH_PRIVACY_POLICY_NOT_ACCEPTED
                    if (gen == g_gen.load()) shell::Abrir(L"open", L"ms-settings:privacy-speech", nullptr, nullptr, SW_SHOWNORMAL);
                    Manda(to, msg, gen, voz::V_PRIVACIDADE,
                          Tr(L"Para ditar, ligue o \"Reconhecimento de fala online\" em Configurações > Privacidade e Segurança > Fala."));
                } else if (hr == 0x80070005) {
                    Manda(to, msg, gen, voz::V_ERRO,
                          Tr(L"O Windows não deixou usar o microfone. Permita o acesso em Configurações > Privacidade > Microfone."));
                } else {
                    Manda(to, msg, gen, voz::V_ERRO,
                          Tr(L"Não deu para ouvir agora. Confira se há um microfone ligado e tente novamente."));
                }
            } catch (...) {
                Manda(to, msg, gen, voz::V_ERRO,
                      Tr(L"Não deu para ouvir agora. Confira se há um microfone ligado e tente novamente."));
            }
            if (apartment) winrt::uninit_apartment();
            LimpaSessao(gen);
        }).detach();
    } catch (...) {
        Log(L"voz: não foi possível criar a thread de reconhecimento");
        Manda(to, msg, gen, voz::V_ERRO,
              Tr(L"Não foi possível iniciar o reconhecimento de fala. Tente novamente."));
        LimpaSessao(gen);
    }
}
