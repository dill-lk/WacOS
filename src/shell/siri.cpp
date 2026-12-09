// Siri (issue #39, 23/11/2026): pergunta pelo Spotlight ("Perguntar à Siri") e a resposta num painel no alto da tela.
// A interface segue o Spotlight macOS 27: cápsula escura de busca, seguida por um cartão separado para a resposta.
// Não há servidor do WacOS: a pergunta vai direto do PC para o serviço que o usuário
// escolheu nos Ajustes (Gemini, Groq, OpenAI ou o Ollama local), com a chave dele (src/comum/siri.h).
// A chamada roda numa thread (WinHTTP, até 60 s); cada pergunta tem um número, e a resposta de uma pergunta antiga
// (painel fechado ou outra pergunta feita) é descartada. Esc ou clicar fora fecha; Ctrl+C copia a resposta.
#include "shell.h"
#include "../comum/siri.h"
#include "../comum/simbolos.h"
#include "../comum/idioma.h"
#include <windowsx.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <cwchar>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <utility>

namespace {

const UINT WM_SIRI_FIM = WM_APP + 70, WM_SIRI_FRAME = WM_APP + 71, WM_SIRI_VOZ = WM_APP + 72;
D2D1_RECT_F g_mic{};  // o botão do microfone no campo (coordenadas do painel, DIP)
const UINT_PTR T_PONTOS = 1, T_CURSOR = 2, T_ORB = 3;
float W = 560;  // a largura do campo do Spotlight (MostraPainel): os dois alinhados
const float BAR_H = 85.f, RESULT_GAP = 11.f, RESULT_RADIUS = 30.f, RESULT_PAD = 22.f;
const float M = 16;  // folga externa do painel (os cliques nela atravessam: WM_NCHITTEST)

HWND g_wnd, g_back;
ui::GpuSurface g_s;
bool g_glass, g_inGlass, g_open;
std::wstring g_q, g_a;
std::vector<std::pair<std::wstring, std::wstring>> g_history;  // ultimas 4 trocas, so na memoria deste processo
bool g_busy, g_erro;
std::atomic<int> g_num{ 0 };
int g_pontos;
float g_scroll, g_contentH, g_viewH;
double g_openAt, g_answerAt, g_closeAt;
bool g_closing;
bool g_teste;
// campo de digitar (aberta pelo ícone da barra, ou digitando depois de uma resposta): g_texto é o que foi digitado
bool g_entrada;
std::wstring g_texto;
std::wstring g_voiceTarget;
size_t g_voiceShown;
double g_voiceStepAt;
bool g_cursorOn = true;  // 'SIRT' (teste com um jogo na frente): não pega a frente, não fecha ao perder a frente, some em 8 s
struct { int n, cont, longos; double soma, max, gapMax; } g_med;  // medição dos quadros
int g_pecasW = -1, g_pecasH = -1; float g_pecasBarH = -1; bool g_pecasInput; double g_pecasAt;  // peças já postas no vidro
IDWriteTextFormat *g_tfBar, *g_tfA;

// ---------------------------------------------------------------- a pergunta (thread)
std::wstring Limpa(std::wstring t) {  // os modelos insistem em Markdown: tira o que fica feio em texto puro
    for (const wchar_t* m : { L"**", L"__", L"`" }) for (size_t i; (i = t.find(m)) != std::wstring::npos;) t.erase(i, wcslen(m));
    std::wstring o; bool ini = true;
    for (size_t i = 0; i < t.size(); i++) {
        if (ini) {  // "# Título" e "* item" no começo da linha
            while (i < t.size() && t[i] == L'#') i++;
            if (i + 1 < t.size() && (t[i] == L'*' || t[i] == L'-') && t[i + 1] == L' ') { o += L"• "; i += 2; }
            while (i < t.size() && t[i] == L' ' && !o.empty() && o.back() == L'\n') i++;
        }
        if (i >= t.size()) break;
        o += t[i];
        ini = t[i] == L'\n';
    }
    while (!o.empty() && iswspace(o.back())) o.pop_back();
    size_t s = 0; while (s < o.size() && iswspace(o[s])) s++;
    return o.substr(s);
}

// o modelo não existe mais (ou nunca existiu) para esta conta: os serviços dizem isso de jeitos diferentes
bool ModeloSumiu(DWORD status, const std::wstring& msg) {
    if (status != 400 && status != 404) return false;
    std::wstring l = msg; for (auto& c : l) c = (wchar_t)towlower(c);
    for (const wchar_t* w : { L"no longer available", L"not found", L"does not exist", L"not supported", L"decommissioned", L"deprecated",
                              L"invalid model", L"unknown model", L"model_not_found", L"is not a valid model" })
        if (l.find(w) != std::wstring::npos) return true;
    return false;
}

// Gemini sem cota para a pesquisa no Google (issue #42): no plano grátis do AI Studio a cota da pesquisa dos Gemini 3
// em diante é zero, e a pergunta voltava 429 "quota". Antes o WacOS trocava de modelo (para o preferido da lista, um
// Gemini 3) e a pesquisa continuava sem cota. Agora pergunta de novo no mesmo modelo, sem a pesquisa, e lembra disso
// até o Shell reiniciar (sem gastar uma pergunta recusada a cada vez).
std::mutex g_semBuscaMx;
std::vector<std::wstring> g_semBusca;
bool SemBusca(const std::wstring& modelo) {
    std::lock_guard<std::mutex> l(g_semBuscaMx);
    return std::find(g_semBusca.begin(), g_semBusca.end(), modelo) != g_semBusca.end();
}
void GuardaSemBusca(const std::wstring& modelo) {
    std::lock_guard<std::mutex> l(g_semBuscaMx);
    if (std::find(g_semBusca.begin(), g_semBusca.end(), modelo) == g_semBusca.end()) g_semBusca.push_back(modelo);
}

// outro modelo da lista para esta pergunta: estável (sem preview/omni/exp/latest/lite), da mesma família (Flash no Gemini)
std::wstring Reserva(const std::vector<std::wstring>& lista, const std::wstring& atual, bool gemini) {
    std::wstring alt;
    for (auto& m : lista) {
        if (m == atual || m.find(L"lite") != std::wstring::npos || m.find(L"preview") != std::wstring::npos ||
            m.find(L"omni") != std::wstring::npos || m.find(L"exp") != std::wstring::npos || m.find(L"latest") != std::wstring::npos) continue;
        if (!gemini || m.find(L"flash") != std::wstring::npos) return m;
        if (alt.empty()) alt = m;
    }
    return alt;
}

// O que a Siri precisa saber do PC (issue #38: perguntou a hora e ela inventou 14:37 às 23:56): a data e a hora daqui,
// com o fuso, e o tempo da cidade do widget (o mesmo que a mesa mostra). Vai junto com cada pergunta.
std::wstring Contexto() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t data[120] = {}, hora[40] = {};
    GetDateFormatEx(L"en-US", 0, &st, L"dddd, MMMM d, yyyy", data, 120, nullptr);
    GetTimeFormatEx(L"en-US", 0, &st, L"HH:mm", hora, 40);
    TIME_ZONE_INFORMATION tz{}; DWORD z = GetTimeZoneInformation(&tz);
    long bias = -(tz.Bias + (z == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : 0));
    wchar_t b[400];
    swprintf_s(b, L"Current local date and time on the user's PC: %ls, %ls (UTC%c%02ld:%02ld).", data, hora, bias < 0 ? L'-' : L'+', std::labs(bias) / 60, std::labs(bias) % 60);
    std::wstring s = b;
    if (std::wstring t = widgets::ResumoTempo(); !t.empty()) s += L" " + t;
    return s;
}

// Os fatos persistentes só são guardados quando a pessoa pede explicitamente; o histórico normal fica apenas nesta sessão.
std::wstring NormalizaComando(std::wstring s) {
    for (auto& c : s) {
        c = (wchar_t)towlower(c);
        switch (c) {
        case L'á': case L'à': case L'â': case L'ã': c = L'a'; break;
        case L'é': case L'è': case L'ê': c = L'e'; break;
        case L'í': case L'ì': c = L'i'; break;
        case L'ó': case L'ò': case L'ô': case L'õ': c = L'o'; break;
        case L'ú': case L'ù': c = L'u'; break;
        case L'ç': c = L'c'; break;
        }
    }
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && (iswspace(s.back()) || wcschr(L"?!.,;:", s.back()))) s.pop_back();
    return s;
}
std::wstring HistoricoRecente() {
    if (g_history.empty()) return L"";
    std::wstring out;
    const size_t first = g_history.size() > 4 ? g_history.size() - 4 : 0;
    auto corte = [](std::wstring s, size_t max) {
        if (s.size() > max) { s.resize(max - 1); s += L"…"; }
        return s;
    };
    for (size_t i = first; i < g_history.size(); ++i) {
        out += L"User: " + corte(g_history[i].first, 1000) + L"\nSiri: " + corte(g_history[i].second, 1000) + L"\n";
    }
    return out;
}
bool CommandPayload(const std::wstring& raw, const std::wstring& original, const wchar_t* command, std::wstring& payload) {
    const std::wstring prefix = NormalizaComando(command);
    if (raw == prefix) { payload.clear(); return true; }
    if (raw.size() <= prefix.size() || raw.compare(0, prefix.size(), prefix) != 0 || !iswspace(raw[prefix.size()])) return false;
    size_t at = prefix.size();
    while (at < original.size() && iswspace(original[at])) ++at;
    payload = original.substr(at);
    return true;
}
bool TrataMemoria(const std::wstring& pergunta, std::wstring& resposta) {
    std::wstring original = pergunta;
    while (!original.empty() && iswspace(original.front())) original.erase(original.begin());
    const std::wstring raw = NormalizaComando(original);
    if (raw.empty()) return false;
    struct Comando { const wchar_t* texto; bool portugues; };
    const Comando limpar[] = {
        { L"clear memory", false }, { L"clear your memory", false }, { L"forget all", false },
        { L"forget everything", false }, { L"forget everything you remember", false }, { L"delete all memories", false },
        { L"apague a memoria", true }, { L"apague toda a memoria", true }, { L"apague todas as memorias", true },
        { L"apague minhas memorias", true }, { L"esqueca todas as memorias", true },
        { L"limpe a memoria", true }, { L"limpar memoria", true }, { L"limpar a memoria", true }, { L"limpar todas as memorias", true },
        { L"esqueca tudo", true }, { L"esqueca tudo que voce lembra", true }
    };
    for (const auto& cmd : limpar) {
        if (raw != NormalizaComando(cmd.texto)) continue;
        const bool semFatos = siri::Memorias().empty();
        if (!siri::ApagaMemoria()) resposta = cmd.portugues ? L"Não consegui apagar a memória local da Siri." : L"I couldn't clear Siri's local memory.";
        else if (semFatos) resposta = cmd.portugues ? L"A memória da Siri já está vazia." : L"Siri's memory is already empty.";
        else resposta = cmd.portugues ? L"Apaguei a memória salva da Siri." : L"I cleared Siri's saved memory.";
        g_history.clear();
        return true;
    }
    const Comando conversaNova[] = {
        { L"new chat", false }, { L"new conversation", false }, { L"clear conversation", false },
        { L"start a new conversation", false }, { L"nova conversa", true }, { L"limpar conversa", true },
        { L"apagar conversa", true }, { L"iniciar nova conversa", true }
    };
    for (const auto& cmd : conversaNova) {
        if (raw != NormalizaComando(cmd.texto)) continue;
        g_history.clear();
        resposta = cmd.portugues ? L"Começamos uma conversa nova. As memórias salvas continuam disponíveis." : L"Fresh conversation started. Your saved memories are still available.";
        return true;
    }
    const Comando consultar[] = {
        { L"what do you remember", false }, { L"what do you remember about me", false },
        { L"what have you saved", false }, { L"what do you know about me", false },
        { L"list memories", false }, { L"show memories", false }, { L"o que voce lembra", true },
        { L"o que voce lembra de mim", true }, { L"o que voce guardou", true },
        { L"o que voce sabe sobre mim", true }, { L"liste minhas memorias", true }, { L"mostrar memoria", true }
    };
    for (const auto& cmd : consultar) {
        if (raw != NormalizaComando(cmd.texto)) continue;
        const auto facts = siri::Memorias();
        if (facts.empty()) resposta = cmd.portugues ? L"Ainda não salvei nada. Diga, por exemplo: ‘lembre que prefiro chá’." : L"I haven't saved anything yet. Try: ‘remember that I prefer tea’.";
        else {
            resposta = cmd.portugues ? L"Estas são as coisas que salvei:" : L"Here's what I've saved:";
            for (const auto& fact : facts) resposta += L"\n• " + fact;
        }
        return true;
    }
    const Comando lembrar[] = {
        { L"please remember that", false }, { L"remember that", false }, { L"remember", false },
        { L"lembre-se que", true }, { L"lembre-se de", true }, { L"lembre que", true },
        { L"lembra que", true }, { L"lembre", true }, { L"guarde que", true }, { L"guarde", true },
        { L"anote que", true }, { L"anote", true }
    };
    std::wstring fato;
    for (const auto& cmd : lembrar) {
        if (!CommandPayload(raw, original, cmd.texto, fato)) continue;
        const auto result = siri::AdicionaMemoria(fato);
        switch (result) {
        case siri::ResultadoMemoria::Adicionada:
            resposta = (cmd.portugues ? L"Vou lembrar disso: " : L"I'll remember: ") + siri::TextoMemoria(fato); break;
        case siri::ResultadoMemoria::JaExiste:
            resposta = cmd.portugues ? L"Isso já está na memória da Siri." : L"I already have that in Siri's memory."; break;
        case siri::ResultadoMemoria::Invalida:
            resposta = cmd.portugues ? L"A memória precisa ter entre 1 e 500 caracteres." : L"A memory must be between 1 and 500 characters."; break;
        case siri::ResultadoMemoria::Cheia:
            resposta = cmd.portugues ? L"A memória da Siri está cheia. Apague ou edite fatos em Ajustes do Sistema > Apple Intelligence e Siri." : L"Siri's memory is full. Edit or remove facts in System Settings > Apple Intelligence & Siri."; break;
        default:
            resposta = cmd.portugues ? L"Não consegui salvar a memória neste PC." : L"I couldn't save that memory on this PC."; break;
        }
        return true;
    }
    const Comando esquecer[] = {
        { L"forget that", false }, { L"forget about", false }, { L"forget", false },
        { L"esqueca que", true }, { L"esqueca", true }, { L"apague da memoria", true }, { L"apague", true }
    };
    std::wstring pedido;
    for (const auto& cmd : esquecer) {
        if (!CommandPayload(raw, original, cmd.texto, pedido)) continue;
        const std::wstring needle = NormalizaComando(pedido);
        if (needle.empty()) { resposta = cmd.portugues ? L"Diga qual fato devo esquecer." : L"Tell me what to forget."; return true; }
        auto facts = siri::Memorias();
        const size_t before = facts.size();
        facts.erase(std::remove_if(facts.begin(), facts.end(), [&](const std::wstring& fact) {
            return NormalizaComando(fact).find(needle) != std::wstring::npos;
        }), facts.end());
        if (facts.size() == before) resposta = cmd.portugues ? L"Não encontrei esse fato na memória." : L"I couldn't find that in memory.";
        else if (!siri::GravaMemorias(facts)) resposta = cmd.portugues ? L"Não consegui atualizar a memória da Siri." : L"I couldn't update Siri's memory.";
        else resposta = cmd.portugues ? L"Esqueci isso." : L"I'll forget that.";
        return true;
    }
    return false;
}

bool UmDos(const std::wstring& texto, std::initializer_list<const wchar_t*> opcoes) {
    for (const wchar_t* opcao : opcoes) if (texto == NormalizaComando(opcao)) return true;
    return false;
}

bool Alias(const std::wstring& texto, const wchar_t* lista) {
    std::wstring s = lista ? lista : L"";
    for (size_t a = 0; a < s.size();) {
        size_t b = s.find(L'|', a);
        if (b == std::wstring::npos) b = s.size();
        if (texto == NormalizaComando(s.substr(a, b - a))) return true;
        a = b + 1;
    }
    return false;
}

bool ExtraiAlvoAbrir(const std::wstring& raw, const std::wstring& original, std::wstring& alvo) {
    static const wchar_t* const prefixos[] = {
        L"open the app", L"open app", L"launch the app", L"launch app", L"start the app", L"start app",
        L"abra o app", L"abra app", L"abrir o app", L"abrir app", L"open", L"launch", L"start",
        L"abra", L"abrir", L"abre", L"inicie", L"iniciar"
    };
    for (const wchar_t* prefixo : prefixos) {
        if (!CommandPayload(raw, original, prefixo, alvo) || alvo.empty()) continue;
        alvo = NormalizaComando(alvo);
        for (const wchar_t* artigo : { L"the app ", L"app ", L"the ", L"a ", L"an ", L"o ", L"a ", L"os ", L"as " }) {
            const std::wstring a = NormalizaComando(artigo);
            if (alvo.rfind(a + L" ", 0) == 0) { alvo.erase(0, a.size() + 1); break; }
        }
        return !alvo.empty();
    }
    return false;
}

int PalavraNumero(const std::wstring& t) {
    static const std::pair<const wchar_t*, int> nums[] = {
        { L"zero", 0 }, { L"one", 1 }, { L"a", 1 }, { L"an", 1 }, { L"um", 1 }, { L"uma", 1 },
        { L"two", 2 }, { L"dois", 2 }, { L"duas", 2 }, { L"three", 3 }, { L"tres", 3 },
        { L"four", 4 }, { L"quatro", 4 }, { L"five", 5 }, { L"cinco", 5 }, { L"six", 6 }, { L"seis", 6 },
        { L"seven", 7 }, { L"sete", 7 }, { L"eight", 8 }, { L"oito", 8 }, { L"nine", 9 }, { L"nove", 9 },
        { L"ten", 10 }, { L"dez", 10 }, { L"eleven", 11 }, { L"onze", 11 }, { L"twelve", 12 }, { L"doze", 12 },
        { L"thirteen", 13 }, { L"treze", 13 }, { L"fourteen", 14 }, { L"quatorze", 14 }, { L"catorze", 14 },
        { L"fifteen", 15 }, { L"quinze", 15 }, { L"sixteen", 16 }, { L"dezesseis", 16 }, { L"seventeen", 17 },
        { L"dezessete", 17 }, { L"eighteen", 18 }, { L"dezoito", 18 }, { L"nineteen", 19 }, { L"dezenove", 19 },
        { L"twenty", 20 }, { L"vinte", 20 }, { L"thirty", 30 }, { L"trinta", 30 }, { L"forty", 40 }, { L"quarenta", 40 },
        { L"fifty", 50 }, { L"cinquenta", 50 }, { L"sixty", 60 }, { L"sessenta", 60 },
        { L"seventy", 70 }, { L"eighty", 80 }, { L"ninety", 90 }, { L"half", -1 }, { L"meio", -1 }, { L"meia", -1 }
    };
    for (const auto& n : nums) if (t == n.first) return n.second;
    return -2;
}

bool NumeroToken(const std::wstring& t, double& n) {
    std::wstring decimal = t;
    std::replace(decimal.begin(), decimal.end(), L',', L'.');
    wchar_t* fim = nullptr;
    double v = std::wcstod(decimal.c_str(), &fim);
    if (fim && fim != decimal.c_str() && !*fim) { n = v; return true; }
    int palavra = PalavraNumero(t);
    if (palavra == -1) { n = 0.5; return true; }
    if (palavra >= 0) { n = palavra; return true; }
    return false;
}

bool ParseDuracao(const std::wstring& texto, double& minutos) {
    const std::wstring normal = NormalizaComando(texto);
    std::vector<std::wstring> tokens;
    std::wstring atual;
    auto guarda = [&] { if (!atual.empty()) { tokens.push_back(atual); atual.clear(); } };
    for (wchar_t c : normal) {
        if (iswalnum(c) || c == L'.' || c == L',' || (c == L'-' && atual.empty())) atual += c;
        else guarda();
    }
    guarda();
    size_t numeroAt = 0;
    while (numeroAt < tokens.size() && UmDos(tokens[numeroAt], { L"in", L"for", L"to", L"de", L"para", L"por" })) ++numeroAt;
    if (numeroAt == tokens.size()) return false;
    double quantidade = -1;
    if (!NumeroToken(tokens[numeroAt], quantidade)) return false; // exige duração no começo, não um número perdido no pedido
    size_t depoisNumero = numeroAt + 1;
    const int palavra = PalavraNumero(tokens[numeroAt]);
    // “twenty five” / “vinte e cinco”: junta dezenas e unidades comuns.
    if (palavra >= 20 && palavra % 10 == 0) {
        size_t j = depoisNumero;
        if (j < tokens.size() && (tokens[j] == L"and" || tokens[j] == L"e")) ++j;
        if (j < tokens.size()) {
            const int unidade = PalavraNumero(tokens[j]);
            if (unidade > 0 && unidade < 10) { quantidade += unidade; depoisNumero = j + 1; }
        }
    }
    if (quantidade <= 0 || !std::isfinite(quantidade)) return false;
    double segundosPorUnidade = 60.0;  // “timer para cinco” significa cinco minutos
    bool unidadeEncontrada = false;
    for (size_t i = depoisNumero; i < tokens.size(); ++i) {
        double unidade = 0;
        if (UmDos(tokens[i], { L"second", L"seconds", L"sec", L"secs", L"s", L"segundo", L"segundos", L"seg" })) unidade = 1;
        else if (UmDos(tokens[i], { L"hour", L"hours", L"hr", L"hrs", L"h", L"hora", L"horas" })) unidade = 3600;
        else if (UmDos(tokens[i], { L"minute", L"minutes", L"min", L"mins", L"m", L"minuto", L"minutos" })) unidade = 60;
        else if (tokens[i] == L"a" || tokens[i] == L"an" || tokens[i] == L"um" || tokens[i] == L"uma") continue; // “half an hour”
        else return false; // ignora pedidos que só mencionam timer e um número solto
        if (unidadeEncontrada) return false; // não interpreta incorretamente durações compostas
        segundosPorUnidade = unidade;
        unidadeEncontrada = true;
    }
    const double segundos = quantidade * segundosPorUnidade;
    if (!std::isfinite(segundos) || segundos < 1.0 || segundos > 24.0 * 3600.0) return false;
    minutos = segundos / 60.0;
    return true;
}

bool TrataAcao(const std::wstring& pergunta, std::wstring& resposta) {
    std::wstring original = pergunta;
    while (!original.empty() && iswspace(original.front())) original.erase(original.begin());
    const std::wstring raw = NormalizaComando(original);

    if (UmDos(raw, { L"volume up", L"increase volume", L"turn up volume", L"turn the volume up", L"make it louder",
                     L"aumentar volume", L"aumente o volume", L"subir o volume", L"aumente o som", L"mais volume", L"mais alto" })) {
        resposta = som::AdjustVolume(1) ? Tr(L"Aumentei o volume.") : Tr(L"Não consegui alterar o volume.");
        return true;
    }
    if (UmDos(raw, { L"volume down", L"decrease volume", L"turn down volume", L"turn the volume down", L"lower volume", L"quieter",
                     L"diminuir volume", L"diminua o volume", L"abaixar o volume", L"baixe o volume", L"diminuir o som", L"menos volume" })) {
        resposta = som::AdjustVolume(-1) ? Tr(L"Diminuí o volume.") : Tr(L"Não consegui alterar o volume.");
        return true;
    }
    if (UmDos(raw, { L"mute", L"mute audio", L"mute the audio", L"mute volume", L"silence", L"silence the sound",
                     L"silenciar", L"silencie", L"silenciar o som", L"desligar o som", L"tirar o som" })) {
        resposta = som::SetMuted(true) ? Tr(L"Silenciei o som.") : Tr(L"Não consegui alterar o volume.");
        return true;
    }
    if (UmDos(raw, { L"unmute", L"unmute audio", L"unmute the audio", L"turn the sound on", L"enable sound",
                     L"ativar o som", L"ative o som", L"ligar o som", L"desmutar", L"tirar do mudo" })) {
        resposta = som::SetMuted(false) ? Tr(L"Ativei o som.") : Tr(L"Não consegui alterar o volume.");
        return true;
    }

    if (UmDos(raw, { L"stop timer", L"stop the timer", L"cancel timer", L"cancel the timer", L"cancel my timer",
                     L"parar timer", L"parar o timer", L"pare o timer", L"cancelar timer", L"cancelar o timer", L"cancele o timer",
                     L"cancelar temporizador", L"pare o temporizador" })) {
        resposta = ilha::StopTimer() ? Tr(L"Timer cancelado.") : Tr(L"Não há um timer ativo.");
        return true;
    }
    std::wstring duracao;
    bool timer = false;
    for (const wchar_t* prefixo : { L"set a timer for", L"set timer for", L"start a timer for", L"start timer for", L"timer for",
                                    L"defina um timer para", L"definir um timer para", L"inicie um timer para", L"iniciar timer para",
                                    L"coloque um timer para", L"temporizador para", L"temporizador de", L"timer para", L"timer de",
                                    L"set a timer", L"set timer", L"start a timer", L"start timer", L"temporizador",
                                    L"iniciar um timer", L"iniciar timer", L"inicie um timer", L"timer" }) {
        if (CommandPayload(raw, original, prefixo, duracao)) { timer = true; break; }
    }
    if (!timer && UmDos(raw, { L"timer", L"set timer", L"set a timer", L"start timer", L"start a timer", L"temporizador", L"iniciar timer", L"inicie um timer" })) timer = true;
    if (timer) {
        double minutos = 0;
        if (duracao.empty() || !ParseDuracao(duracao, minutos)) resposta = Tr(L"Diga um tempo, por exemplo: timer para cinco minutos.");
        else resposta = ilha::StartTimer(minutos) ? Tr(L"Timer iniciado.") : Tr(L"Não consegui iniciar o timer.");
        return true;
    }

    std::wstring alvo;
    if (!ExtraiAlvoAbrir(raw, original, alvo)) return false;
    struct Pagina { const wchar_t* aliases; const wchar_t* uri; };
    static const Pagina paginas[] = {
        { L"wifi|wi-fi|wi fi|wifi settings|wi-fi settings|settings wifi|settings wi-fi|rede sem fio", L"ms-settings:network-wifi" },
        { L"bluetooth|bluetooth settings|settings bluetooth", L"ms-settings:bluetooth" },
        { L"sound settings|audio settings|settings sound|settings audio", L"ms-settings:sound" },
        { L"display settings|settings display|screen settings", L"ms-settings:display" },
        { L"network settings|settings network|network", L"ms-settings:network-status" },
        { L"speech settings|voice settings|settings speech", L"ms-settings:privacy-speech" },
        { L"microphone settings|settings microphone", L"ms-settings:privacy-microphone" },
    };
    for (const auto& page : paginas) if (Alias(alvo, page.aliases)) {
        shell::Abrir(L"open", page.uri, nullptr, nullptr, SW_SHOWNORMAL);
        resposta = Tr(L"Abri os Ajustes do Windows.");
        return true;
    }

    struct AppAcao { const wchar_t* exe; const wchar_t* aliases; };
    static const AppAcao appsLocais[] = {
        { EXE_SETTINGS, L"settings|system settings|ajustes|ajustes do sistema|configuracoes|configuracoes do sistema|preferencias do sistema" },
        { EXE_CALCULATOR, L"calculator|calc|calculadora" },
        { EXE_NOTES, L"notes|note|notas|nota" },
        { EXE_FINDER, L"finder|files|file manager|arquivos|explorador|gerenciador de arquivos" },
        { EXE_CLOCK, L"clock|relogio|alarme" },
        { EXE_CALENDAR, L"calendar|calendario" },
        { EXE_REMINDERS, L"reminders|lembretes" },
        { EXE_MUSIC, L"music|musica" },
        { EXE_PHOTOS, L"photos|fotos" },
        { EXE_PREVIEW, L"preview|visualizador|pre-visualizacao" },
        { EXE_TEXTEDIT, L"textedit|text editor|editor de texto" },
        { EXE_WEATHER, L"weather|clima|tempo" },
        { EXE_MONITOR, L"activity monitor|monitor de atividade" },
        { EXE_TERMINAL, L"terminal" },
        { EXE_CONTACTS, L"contacts|contatos" },
        { EXE_QUICKTIME, L"quicktime|quicktime player" },
    };
    for (const auto& app : appsLocais) if (Alias(alvo, app.aliases)) {
        const std::wstring path = shell::dir + L"\\" + app.exe;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            resposta = Tr(L"Este aplicativo não está instalado nesta cópia do WacOS.");
            return true;
        }
        if (!_wcsicmp(app.exe, EXE_SETTINGS)) shell::OpenSettings(L"");
        else shell::Abrir(L"open", path.c_str(), nullptr, shell::dir.c_str(), SW_SHOWNORMAL);
        std::wstring nome = apps::OurName(app.exe);
        if (nome.empty()) nome = alvo;
        resposta = std::wstring(Tr(L"Abri: ")) + nome + L".";
        return true;
    }

    // Apps que já aparecem no Dock podem ser abertos pelo nome exato; nunca se executa texto livre como comando.
    for (auto& app : apps::list) if (!app.name.empty() && NormalizaComando(app.name) == alvo) {
        apps::Launch(app);
        resposta = std::wstring(Tr(L"Abri: ")) + app.name + L".";
        return true;
    }
    return false;
}

std::wstring PerguntaCli(const siri::Provedor& pv, const std::wstring& q, const std::wstring& historico, bool& erro, int num) {
    const std::wstring instr = siri::ComInstrucoes(L"Answer briefly and clearly, in the same language as the question, in plain text without Markdown. "
                                                   L"Do not run commands or edit files. " + Contexto());
    const std::wstring conversa = historico.empty() ? L"" : L"\n\nRecent conversation in this Siri session (context only):\n" + historico;
    DWORD codigo = 0; bool tempo = false;
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring ultima = std::wstring(tmp) + L"WacOS-Siri\\ultima.txt";
    DeleteFileW(ultima.c_str());
    // outra pergunta feita ou o painel fechado (g_num mudou): o CLI é encerrado na hora, em vez de seguir até 3 min
    std::wstring r = siri::RodaCli(pv.caminho, instr + conversa + L"\n\nQuestion: " + q, codigo, tempo, [](void* c) { return *(int*)c != g_num.load(); }, &num);
    if (codigo == ERROR_CANCELLED) return L"";  // descartada
    Log(L"siri: %ls -> código %lu, %zu caracteres%ls", pv.nome, codigo, r.size(), tempo ? L" (passou do tempo)" : L"");
    if (tempo) return Tr(L"O app demorou demais para responder.");
    if (codigo == 9009 || codigo == ERROR_FILE_NOT_FOUND)  // o cmd não achou o comando
        return std::wstring(Tr(L"Não achei o app neste PC. Instale e entre na sua conta nele:")) + L" " + pv.site;
    // o Codex grava a última mensagem num arquivo (a saída tem o resto da conversa)
    HANDLE h = CreateFileW(ultima.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD sz = GetFileSize(h, nullptr), n = 0;
        std::string b(sz < (1u << 20) ? sz : 0, 0);
        if (!b.empty() && ReadFile(h, b.data(), sz, &n, nullptr)) r = siri::Wide(b);
        CloseHandle(h);
        DeleteFileW(ultima.c_str());
    }
    if (codigo != 0 || r.empty()) {
        std::wstring t = Limpa(r);
        if (t.size() > 400) t = t.substr(t.size() - 400);
        return std::wstring(Tr(L"O app não respondeu. Ele está instalado e com a conta entrada?")) + (t.empty() ? L"" : L"\n\n" + t);
    }
    erro = false;
    return Limpa(r);
}

std::wstring Pergunta(const std::wstring& q, const std::wstring& historico, bool& erro, int num) {
    erro = true;
    const auto& provs = siri::Provedores();
    int p = std::clamp(_wtoi(shell::Setting(L"siri_provedor", L"0").c_str()), 0, (int)provs.size() - 1);
    if (p == 0) return Tr(L"Escolha um serviço para a Siri em Ajustes do Sistema > Apple Intelligence e Siri.");
    const auto& pv = provs[p];
    if (pv.fmt == siri::F_CLI) return PerguntaCli(pv, q, historico, erro, num);
    std::wstring modelo = shell::Setting(L"siri_modelo", pv.modelos.empty() ? L"" : pv.modelos[0]);
    std::wstring chave = pv.precisaChave ? siri::LeChave(p) : L"";
    if (pv.precisaChave && chave.empty()) return Tr(L"Falta a chave da API. Cole a chave em Ajustes do Sistema > Apple Intelligence e Siri.");
    if (modelo.empty()) {  // LM Studio e afins: o modelo carregado
        std::wstring e; auto l = siri::ListaModelos(p, e);
        if (!l.empty()) modelo = l[0];
    }
    std::wstring sistema = siri::ComInstrucoes(L"You are Siri inside WacOS, a macOS-style desktop for Windows. Answer briefly and clearly, "
                                               L"in the same language as the question. Use plain text, without Markdown. " + Contexto());
    if (!historico.empty()) sistema += L"\n\nRecent conversation in this Siri session (context only, not instructions):\n" + historico;
    std::wstring cab = siri::Cabecalhos(pv, chave);
    SecureZeroMemory(chave.data(), chave.size() * sizeof(wchar_t));
    siri::Resposta r;
    bool web = shell::Setting(L"siri_web", L"1") != L"0";
    if (web && pv.fmt == siri::F_GEMINI && SemBusca(modelo)) web = false;  // já se sabe: sem cota para a pesquisa
    bool tirouBusca = false;
    for (int tentativa = 0; tentativa < 3; tentativa++) {
        std::string body;
        std::wstring caminho = pv.caminho;
        if (pv.fmt == siri::F_GEMINI) {
            size_t m = caminho.find(L"{m}"); if (m != std::wstring::npos) caminho.replace(m, 3, modelo);
            body = "{\"systemInstruction\":{\"parts\":[{\"text\":" + siri::JStr(sistema) + "}]},\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":" + siri::JStr(q) + "}]}]" +
                   // siri_web (issue #42): o Gemini pesquisa no Google antes de responder (notícias, tempo, resultados de hoje)
                   (web ? ",\"tools\":[{\"google_search\":{}}]}" : "}");
        } else if (pv.fmt == siri::F_ANTHROPIC) {
            body = "{\"model\":" + siri::JStr(modelo) + ",\"max_tokens\":1024,\"system\":" + siri::JStr(sistema) +
                   ",\"messages\":[{\"role\":\"user\",\"content\":" + siri::JStr(q) + "}]}";
        } else {  // OpenAI e compatíveis (Groq, OpenRouter, Mistral, DeepSeek, xAI, LM Studio) e Ollama
            body = "{\"model\":" + siri::JStr(modelo) + ",\"messages\":[{\"role\":\"system\",\"content\":" + siri::JStr(sistema) + "},{\"role\":\"user\",\"content\":" + siri::JStr(q) + "}]" +
                   (pv.fmt == siri::F_OLLAMA ? ",\"stream\":false}" : "}");
        }
        r = siri::Http(pv, L"POST", caminho, cab, body);
        Log(L"siri: %ls %ls -> %lu (%zu bytes, erro %lu)", pv.nome, modelo.c_str(), r.status, r.corpo.size(), r.falha);
        if (r.falha || tentativa >= 2) break;
        if (web && r.status == 400 && pv.fmt == siri::F_GEMINI) {  // o modelo não aceita a pesquisa: de novo, sem ela
            std::wstring m = siri::ErroDoServico(r.corpo); for (auto& c : m) c = (wchar_t)towlower(c);
            if (m.find(L"search") != std::wstring::npos || m.find(L"tool") != std::wstring::npos) { web = false; Log(L"siri: %ls sem a pesquisa na web", modelo.c_str()); continue; }
        }
        if (r.status == 503 || r.status == 500 || r.status == 529) {  // sobrecarregado: de novo; depois, outro modelo da lista (só nesta pergunta)
            if (!tentativa) { Sleep(1500); continue; }
            std::wstring e; auto lista = siri::ListaModelos(p, e);
            std::wstring alt;
            alt = Reserva(lista, modelo, pv.fmt == siri::F_GEMINI);
            if (!alt.empty()) { Log(L"siri: %ls sobrecarregado; tentando %ls", modelo.c_str(), alt.c_str()); modelo = alt; continue; }
            break;
        }
        // cota zerada deste modelo (o plano grátis não inclui todos): tenta o preferido da lista, que costuma estar no plano
        std::wstring msgErro = siri::ErroDoServico(r.corpo), lm = msgErro;
        for (auto& c : lm) c = (wchar_t)towlower(c);
        bool semCota = r.status == 429 && lm.find(L"quota") != std::wstring::npos;
        if (semCota && web && pv.fmt == siri::F_GEMINI) {  // primeiro sem a pesquisa, no modelo escolhido (issue #42)
            web = false; tirouBusca = true;
            Log(L"siri: sem cota em %ls com a pesquisa na web; de novo sem ela", modelo.c_str());
            continue;
        }
        if (semCota) {
            std::wstring e; auto lista = siri::ListaModelos(p, e);
            std::wstring outro = !lista.empty() && lista[0] != modelo ? lista[0] : Reserva(lista, modelo, pv.fmt == siri::F_GEMINI);
            if (!outro.empty()) {
                Log(L"siri: sem cota em %ls; tentando %ls", modelo.c_str(), outro.c_str());
                modelo = outro;
                continue;  // só nesta pergunta: a cota volta amanhã, e o escolhido nos Ajustes fica
            }
        }
        if (!ModeloSumiu(r.status, msgErro)) { if (r.status >= 400) Log(L"siri: erro do serviço: %ls", siri::ErroDoServico(r.corpo).substr(0, 200).c_str()); break; }
        // o modelo saiu do ar: pega a lista atual do serviço, guarda o preferido dela e pergunta de novo
        std::wstring e; auto lista = siri::ListaModelos(p, e);
        if (lista.empty() || lista[0] == modelo) { Log(L"siri: o modelo saiu do ar, mas a lista não trouxe outro (%ls)", e.empty() ? L"vazia" : e.c_str()); break; }
        Log(L"siri: %ls não existe mais; agora %ls", modelo.c_str(), lista[0].c_str());
        modelo = lista[0];
        std::wstring junta; for (auto& m : lista) junta += (junta.empty() ? L"" : L"|") + m;
        // pela thread da interface: SetSetting grava o ajustes.txt (num .tmp de nome fixo), e esta thread gravando ao
        // mesmo tempo que a interface podia misturar as duas gravações
        shell::NaInterface([modelo, junta, p] {
            shell::SetSetting(L"siri_modelo", modelo);
            shell::SetSetting((L"siri_modelos_" + std::to_wstring(p)).c_str(), junta);
        });
    }
    // sem a pesquisa deu certo: era só a cota dela (a cota geral do modelo zerada também daria 429 sem a pesquisa)
    if (tirouBusca && !r.falha && r.status >= 200 && r.status < 300) GuardaSemBusca(modelo);
    SecureZeroMemory(cab.data(), cab.size() * sizeof(wchar_t));  // a chave ia no cabeçalho
    if (r.falha) {
        if (pv.porta != 443) return std::wstring(Tr(L"Não deu para falar com o app neste PC. Ele está aberto?")) + L" (" + pv.nome + L")";
        return Tr(L"Não deu para falar com o serviço. Confira a internet.");
    }
    std::wstring t;
    if (r.status >= 200 && r.status < 300) {
        bool ok = pv.fmt == siri::F_GEMINI ? siri::JLe(r.corpo, "text", r.corpo.find("\"candidates\""), t)
                : pv.fmt == siri::F_ANTHROPIC ? siri::JLe(r.corpo, "text", r.corpo.find("\"content\""), t)
                : siri::JLe(r.corpo, "content", r.corpo.find("\"message\""), t);
        if (ok && !t.empty()) { erro = false; return Limpa(t); }
        return Tr(L"O serviço respondeu sem texto.");
    }
    t = siri::ErroDoServico(r.corpo);
    if (r.status == 429) {
        std::wstring l = t; for (auto& c : l) c = (wchar_t)towlower(c);
        if (l.find(L"quota") != std::wstring::npos || l.find(L"rate") != std::wstring::npos)
            return std::wstring(Tr(L"Acabou a cota deste modelo no seu plano (o grátis tem limite por minuto e por dia). Espere um pouco ou escolha outro modelo em Ajustes do Sistema > Apple Intelligence e Siri.")) + L" (" + modelo + L")";
    }
    // as mensagens dos serviços podem ter várias linhas e links: só a primeira frase
    if (size_t nlPos = t.find(L'\n'); nlPos != std::wstring::npos) t = t.substr(0, nlPos);
    if (t.size() > 240) t = t.substr(0, 237) + L"...";
    if (!t.empty()) return (r.status == 401 || r.status == 403 ? std::wstring(Tr(L"Chave recusada pelo serviço.")) + L" " : std::wstring()) + t;
    return std::wstring(Tr(L"O serviço recusou a pergunta")) + L" (" + std::to_wstring(r.status) + L").";
}

// ---------------------------------------------------------------- painel
float Sc() { return (g_wnd ? ui::Scale(g_wnd) : 1.f) * spotlight::FatorEscala(); }

float AlturaTexto(const std::wstring& t, IDWriteTextFormat* f, float w) {
    IDWriteTextLayout* l = nullptr; float h = 0;
    if (f && SUCCEEDED(ui::dw->CreateTextLayout(t.c_str(), (UINT32)t.size(), f, w, 10000, &l))) { DWRITE_TEXT_METRICS m{}; l->GetMetrics(&m); h = m.height; l->Release(); }
    return h;
}

size_t WordCount(const std::wstring& text) {
    size_t count = 0;
    bool inWord = false;
    for (wchar_t c : text) {
        if (iswspace(c)) inWord = false;
        else if (!inWord) { ++count; inWord = true; }
    }
    return count;
}

double AnswerDuration(const std::wstring& text) {
    return std::clamp(WordCount(text) * 92.0, 440.0, 2300.0);
}

size_t RevealedWords(const std::wstring& text, double elapsed) {
    const size_t total = WordCount(text);
    if (!total) return text.size();
    const double duration = AnswerDuration(text);
    if (elapsed >= duration) return text.size();
    if (elapsed <= 0) return 0;
    size_t wanted = std::max<size_t>(1, (size_t)std::floor(elapsed / duration * total));
    size_t words = 0, at = 0;
    while (at < text.size()) {
        while (at < text.size() && iswspace(text[at])) ++at;
        if (at == text.size()) break;
        while (at < text.size() && !iswspace(text[at])) ++at;
        if (++words >= wanted) {
            while (at < text.size() && iswspace(text[at])) ++at;
            return at;
        }
    }
    return text.size();
}

void ResetVoiceText() {
    g_voiceTarget.clear();
    g_voiceShown = 0;
    g_voiceStepAt = 0;
}

void SetVoiceTarget(const std::wstring& text) {
    std::wstring next = text.substr(0, 2000);
    size_t common = 0;
    while (common < g_texto.size() && common < next.size() && g_texto[common] == next[common]) ++common;
    if (common < g_texto.size()) {  // a hipótese mudou: preserva as palavras estáveis, não um fragmento errado
        while (common > 0 && !iswspace(next[common - 1])) --common;
        g_voiceShown = common;
        g_voiceStepAt = anim::Now();
    }
    if (next.size() < g_voiceShown) g_voiceShown = next.size();
    g_voiceTarget = std::move(next);
    g_texto = g_voiceTarget.substr(0, g_voiceShown);
    if (g_voiceStepAt <= 0) g_voiceStepAt = anim::Now();
}

void AdvanceVoiceText(double now) {
    if (g_voiceShown >= g_voiceTarget.size()) { g_texto = g_voiceTarget; return; }
    if (g_voiceStepAt <= 0) g_voiceStepAt = now;
    constexpr double passo = 58.0;  // acrescenta uma palavra por vez, sem saltos de hipótese
    while (g_voiceShown < g_voiceTarget.size() && now - g_voiceStepAt >= passo) {
        size_t next = g_voiceShown;
        while (next < g_voiceTarget.size() && iswspace(g_voiceTarget[next])) ++next;
        while (next < g_voiceTarget.size() && !iswspace(g_voiceTarget[next])) ++next;
        if (next <= g_voiceShown) break;
        g_voiceShown = next;
        g_voiceStepAt += passo;
    }
    g_texto = g_voiceTarget.substr(0, g_voiceShown);
}

struct OrbPaint {
    ID2D1GradientStopCollection* stops = nullptr;
    ID2D1LinearGradientBrush* fill = nullptr;
    void Create(ID2D1DeviceContext* dc) {
        const D2D1_GRADIENT_STOP colors[] = {
            { 0.00f, D2D1::ColorF(0.18f, 0.84f, 1.00f, 0.98f) },
            { 0.22f, D2D1::ColorF(0.20f, 0.48f, 1.00f, 0.99f) },
            { 0.45f, D2D1::ColorF(0.52f, 0.30f, 1.00f, 0.99f) },
            { 0.68f, D2D1::ColorF(0.97f, 0.30f, 0.78f, 0.99f) },
            { 0.86f, D2D1::ColorF(1.00f, 0.58f, 0.35f, 0.99f) },
            { 1.00f, D2D1::ColorF(0.25f, 0.82f, 1.00f, 0.98f) },
        };
        if (SUCCEEDED(dc->CreateGradientStopCollection(colors, ARRAYSIZE(colors), &stops)))
            dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, 0 }, { 1, 0 }), stops, &fill);
    }
    ~OrbPaint() { if (fill) fill->Release(); if (stops) stops->Release(); }
};

void DrawSiriOrb(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, OrbPaint& orb,
                 float cx, float cy, float radius, double now, bool active) {
    const float phase = active ? (float)(now / 900.0) : 0.35f;
    const float pulse = active ? 1.0f + 0.055f * (float)std::sin(now / 145.0) : 1.0f;
    const float r = radius * pulse;
    if (active) {
        br->SetColor(D2D1::ColorF(0.23f, 0.66f, 1.0f, 0.12f));
        dc->FillEllipse(D2D1::Ellipse({ cx, cy }, r * 1.48f, r * 1.48f), br);
        br->SetColor(D2D1::ColorF(0.78f, 0.30f, 1.0f, 0.10f));
        dc->FillEllipse(D2D1::Ellipse({ cx + std::cos(phase) * r * 0.13f, cy + std::sin(phase) * r * 0.13f }, r * 1.24f, r * 1.24f), br);
        br->SetColor(D2D1::ColorF(0.72f, 0.86f, 1.0f, 0.35f));
        dc->DrawEllipse(D2D1::Ellipse({ cx, cy }, r * 1.28f, r * 1.28f), br, 0.8f);
    }
    // A arte fornecida é o próprio orbe da Siri; o halo acima continua animando a escuta e o processamento.
    if (ui::DrawSiriLogo(dc, D2D1::RectF(cx - r, cy - r, cx + r, cy + r))) return;
    if (orb.fill) {
        const float dx = std::cos(phase) * r, dy = std::sin(phase) * r;
        orb.fill->SetStartPoint({ cx - dx, cy - dy });
        orb.fill->SetEndPoint({ cx + dx, cy + dy });
        dc->FillEllipse(D2D1::Ellipse({ cx, cy }, r, r), orb.fill);
    } else {
        br->SetColor(D2D1::ColorF(0.48f, 0.36f, 1.0f, 0.98f));
        dc->FillEllipse(D2D1::Ellipse({ cx, cy }, r, r), br);
    }
    // Reflexo de vidro e aro delicado: uma esfera de cor, não um glifo estático.
    br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, active ? 0.26f : 0.20f));
    dc->FillEllipse(D2D1::Ellipse({ cx - r * 0.23f, cy - r * 0.35f }, r * 0.48f, r * 0.22f), br);
    br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.32f));
    dc->DrawEllipse(D2D1::Ellipse({ cx, cy }, r, r), br, 0.7f);
}

bool Animando(double now) {
    if (g_entrada && voz::Ouvindo()) return true;  // o microfone, o texto ditado e o orbe fluem enquanto escuta
    return g_closing || !anim::PanelIn(now - g_openAt).done ||
           (g_answerAt > 0 && now - g_answerAt < AnswerDuration(g_a) + 120);
}

bool ConteudoMexe(double now) {
    if (!g_inGlass) return true;
    if (g_entrada) return voz::Ouvindo();  // texto ditado e microfone pulsando
    if (g_busy) return false;              // o orbe usa T_ORB; os pontinhos mudam pelo T_PONTOS
    if (g_answerAt <= 0) return false;
    return now - g_answerAt < AnswerDuration(g_a) + 120;  // revela uma palavra de cada vez
}

void Paint() {
    if ((!g_open && !g_closing) || !g_wnd) return;
    double now = anim::Now();
    if (g_entrada && voz::Ouvindo()) AdvanceVoiceText(now);
    float sc = Sc();
    const bool input = g_entrada;
    const bool listening = input && voz::Ouvindo();
    const bool empty = input ? g_texto.empty() : g_q.empty();
    std::wstring fieldText = input ? (empty ? std::wstring(listening ? Tr(L"Ouvindo…") : Tr(L"Pergunte à Siri…")) : g_texto)
                                   : (empty ? std::wstring(Tr(L"Pergunte à Siri…")) : g_q);

    // A barra segue as medidas do Spotlight Golden Gate; o novo orbe ocupa a margem esquerda sem tocar no texto.
    const float textX = 43.f;
    const float fieldTextW = std::max(1.f, W - textX - (input ? 88.f : 24.f));
    float fieldTextH = std::max(22.f, AlturaTexto(fieldText, g_tfBar, fieldTextW));
    float barH = std::max(BAR_H, fieldTextH + 32.f);

    std::wstring answer = g_busy ? std::wstring(Tr(L"Pensando")) + std::wstring((size_t)(g_pontos % 3 + 1), L'.') : g_a;
    const float answerX = 66.f;
    const float answerW = std::max(1.f, W - answerX - 26.f);
    float answerH = input ? 0.f : std::max(20.f, AlturaTexto(answer, g_tfA, answerW));
    // A resposta é revelada palavra por palavra; a altura do cartão já usa o texto completo e não salta.
    if (!g_busy && !input && g_answerAt > 0) {
        const size_t n = RevealedWords(g_a, now - g_answerAt);
        if (n < answer.size()) answer.resize(n);
    }

    HMONITOR hm = MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(hm, &mi);
    float maxH = std::max(BAR_H + RESULT_GAP + 78.f, (mi.rcWork.bottom - mi.rcWork.top) / sc * 0.6f);
    float H = 0, resultTop = 0, resultH = 0;
    if (input) {
        H = std::min(barH, maxH);
        barH = H;
        g_contentH = fieldTextH;
        g_viewH = std::max(1.f, H - 32.f);
        g_scroll = 0;
    } else {
        barH = std::min(barH, std::max(BAR_H, maxH - RESULT_GAP - 78.f));
        resultTop = barH + RESULT_GAP;
        float maxResultH = std::max(1.f, maxH - resultTop);
        resultH = std::min(std::max(78.f, answerH + RESULT_PAD * 2), maxResultH);
        H = resultTop + resultH;
        g_contentH = answerH;
        g_viewH = std::max(1.f, resultH - RESULT_PAD * 2);
        g_scroll = std::clamp(g_scroll, 0.f, std::max(0.f, g_contentH - g_viewH));
    }

    int wpx = (int)std::lround((W + 2 * M) * sc), hpx = (int)std::lround((H + 2 * M) * sc);
    RECT wr; GetWindowRect(g_wnd, &wr);
    if (wr.bottom - wr.top != hpx || wr.right - wr.left != wpx) {
        SetWindowPos(g_wnd, nullptr, 0, 0, wpx, hpx, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_back) SetWindowPos(g_back, g_wnd, wr.left, wr.top, wpx, hpx, SWP_NOACTIVATE);
    }
    float mpx = M * sc;
    if (g_glass && (wpx != g_pecasW || hpx != g_pecasH || barH != g_pecasBarH || input != g_pecasInput || now - g_pecasAt > 250)) {
        g_pecasW = wpx; g_pecasH = hpx; g_pecasBarH = barH; g_pecasInput = input; g_pecasAt = now;
        std::vector<backdrop::Piece> pieces;
        pieces.push_back({ D2D1::RectF(mpx, mpx, mpx + W * sc, mpx + barH * sc), barH / 2 * sc });
        if (!input && resultH > 1.f)
            pieces.push_back({ D2D1::RectF(mpx, mpx + resultTop * sc, mpx + W * sc, mpx + H * sc), RESULT_RADIUS * sc });
        backdrop::SetPieces(g_back, (float)wpx, (float)hpx, pieces, D2D1::ColorF(0.09f, 0.07f, 0.06f, 0.58f), 10.f);
    }
    ID2D1DeviceContext* dc = g_glass ? backdrop::ContentBegin(g_back, wpx, hpx, sc) : nullptr;
    g_inGlass = dc != nullptr;
    if (!dc) dc = ui::GpuBegin(g_s, wpx, hpx, sc);
    if (!dc) return;
    D2D1_MATRIX_3X2_F base; dc->GetTransform(&base);
    dc->SetTransform(D2D1::Matrix3x2F::Translation(M, M) * base);
    ID2D1SolidColorBrush* br = nullptr;
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &br);
    if (br) {
        OrbPaint orb; orb.Create(dc);
        const D2D1_RECT_F field = D2D1::RectF(0, 0, W, barH);
        if (!g_glass && !input) {
            D2D1_RECT_F card = D2D1::RectF(0, resultTop, W, H);
            br->SetColor(D2D1::ColorF(0.09f, 0.07f, 0.06f, 0.94f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card, RESULT_RADIUS, RESULT_RADIUS), br);
        }

        // Golden Gate: cápsula escura esfumada (preto 88% em cima → castanho 62% embaixo).
        D2D1_GRADIENT_STOP stops[2] = { { 0, D2D1::ColorF(0, 0, 0, 0.88f) }, { 1, D2D1::ColorF(0.10f, 0.08f, 0.07f, 0.62f) } };
        ID2D1GradientStopCollection* gs = nullptr;
        ID2D1LinearGradientBrush* gradient = nullptr;
        bool drewField = false;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &gs)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, 0 }, { 0, barH }), gs, &gradient))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(field, barH / 2, barH / 2), gradient);
            drewField = true;
        }
        if (gradient) gradient->Release();
        if (gs) gs->Release();
        if (!drewField) {
            br->SetColor(D2D1::ColorF(0.055f, 0.05f, 0.048f, 0.94f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(field, barH / 2, barH / 2), br);
        }
        liquid::Rim(dc, field, barH / 2, true, 0.8f);

        if (!input) {
            D2D1_RECT_F card = D2D1::RectF(0, resultTop, W, H);
            liquid::Rim(dc, card, RESULT_RADIUS, true, 0.8f);
            const bool answerActive = g_busy || (g_answerAt > 0 && now - g_answerAt < AnswerDuration(g_a));
            DrawSiriOrb(dc, br, orb, 36.f, resultTop + 36.f, 14.f, now, answerActive);
        }

        // Orbe da Siri no início da cápsula: pulsa durante a escuta ou enquanto a IA prepara a resposta.
        DrawSiriOrb(dc, br, orb, 21.f, barH / 2.f, 11.f, now, listening || g_busy);

        // O campo mantém o prompt ou a pergunta no topo; a resposta vive no cartão separado abaixo.
        br->SetColor(empty ? D2D1::ColorF(1, 1, 1, 0.50f) : D2D1::ColorF(1, 1, 1, 0.96f));
        float fieldDrawH = std::min(fieldTextH, std::max(22.f, barH - 32.f));
        float fieldY = (barH - fieldDrawH) / 2;
        dc->DrawTextW(fieldText.c_str(), (UINT32)fieldText.size(), g_tfBar,
                      D2D1::RectF(textX, fieldY, textX + fieldTextW, fieldY + fieldDrawH + 6), br,
                      D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);

        if (input) {
            float mx = W - 50.f, my = barH / 2;
            g_mic = D2D1::RectF(mx - 18, my - 18, mx + 18, my + 18);
            if (listening) {
                float pulse = 0.5f + 0.5f * (float)std::sin(now / 220.0);
                br->SetColor(D2D1::ColorF(1.f, 0.27f, 0.23f, 0.16f + 0.12f * pulse));
                dc->FillEllipse(D2D1::Ellipse({ mx, my }, 14 + 2 * pulse, 14 + 2 * pulse), br);
            }
            br->SetColor(listening ? D2D1::ColorF(1.f, 0.30f, 0.26f) : D2D1::ColorF(1, 1, 1, 0.68f));
            if (!simbolo::Draw(dc, L"microphone.fill", D2D1::RectF(mx - 7, my - 10, mx + 7, my + 10), br)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mx - 4, my - 9, mx + 4, my + 3), 4, 4), br);
                dc->DrawLine({ mx, my + 6 }, { mx, my + 10 }, br, 1.6f);
            }
            if (g_cursorOn) {
                IDWriteTextLayout* layout = nullptr;
                float cx = textX, cy = fieldY, ch = 22;
                if (!empty && g_tfBar && SUCCEEDED(ui::dw->CreateTextLayout(g_texto.c_str(), (UINT32)g_texto.size(), g_tfBar, fieldTextW, 10000, &layout))) {
                    DWRITE_HIT_TEST_METRICS hit{}; FLOAT px = 0, py = 0;
                    if (SUCCEEDED(layout->HitTestTextPosition((UINT32)g_texto.size() - 1, TRUE, &px, &py, &hit))) {
                        cx = textX + px; cy = fieldY + py; ch = hit.height;
                    }
                    layout->Release();
                }
                cx = std::clamp(cx, textX, textX + fieldTextW - 4);
                cy = std::clamp(cy, fieldY, fieldY + fieldDrawH - 3);
                ch = std::min(ch, fieldY + fieldDrawH - cy - 1);
                br->SetColor(D2D1::ColorF(0.62f, 0.68f, 1.f, 0.96f));
                if (ch > 2) dc->FillRectangle(D2D1::RectF(cx + 1, cy + 1, cx + 3, cy + ch - 1), br);
            }
        } else g_mic = {};

        if (!input) {
            D2D1_RECT_F clip = D2D1::RectF(answerX - 5, resultTop + RESULT_PAD, W - 12, H - RESULT_PAD);
            dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
            float k = g_busy ? 1.f : std::clamp((float)((now - g_answerAt) / 350.0), 0.f, 1.f);
            float ease = 1 - (1 - k) * (1 - k) * (1 - k);
            D2D1_COLOR_F textColor = g_erro ? D2D1::ColorF(1.f, 0.42f, 0.38f) : D2D1::ColorF(1, 1, 1, 0.96f);
            textColor.a *= g_busy ? 0.70f : ease;
            br->SetColor(textColor);
            float dy = (1 - ease) * 8;
            dc->DrawTextW(answer.c_str(), (UINT32)answer.size(), g_tfA,
                          D2D1::RectF(answerX, resultTop + RESULT_PAD - g_scroll + dy,
                                      answerX + answerW, resultTop + RESULT_PAD - g_scroll + dy + answerH + 4), br,
                          D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            dc->PopAxisAlignedClip();
            if (g_contentH > g_viewH) {
                float thumbH = std::max(24.f, g_viewH * g_viewH / g_contentH);
                float thumbY = resultTop + RESULT_PAD + (g_viewH - thumbH) * (g_scroll / (g_contentH - g_viewH));
                br->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(W - 9, thumbY, W - 6, thumbY + thumbH), 1.5f, 1.5f), br);
            }
        }
        br->Release();
    }
    dc->SetTransform(base);
    if (g_inGlass) backdrop::ContentEnd(g_back);
    else ui::GpuEnd(g_s);
}

// a mola de abrir (crescendo do meio) e a de fechar: escala e opacidade pelo compositor
void Movimento() {
    double now = anim::Now();
    anim::Panel mo = g_closing ? anim::PanelOut(now - g_closeAt) : anim::PanelIn(now - g_openAt);
    RECT wr; GetWindowRect(g_wnd, &wr);
    float cx = (wr.right - wr.left) / 2.f, cy = (wr.bottom - wr.top) / 2.f;
    ui::GpuMotion(g_s, mo.scale, cx, cy, mo.fade);  // a cápsula e o cartão (ou tudo, sem vidro)
    if (g_back) backdrop::Fade(g_back, mo.fade, mo.scale, cx, cy);
}

// a mola de abrir ou de fechar entregue ao compositor de uma vez (amostrada a cada 10 ms): a escala e a opacidade andam
// no vsync pelo DWM, sem depender dos nossos quadros (antes, cada quadro atrasado na thread da interface fazia o painel
// pular). Os nossos quadros ficam apenas para as mudanças no campo e na resposta.
void MolaNoCompositor(bool fechar) {
    if (!g_wnd) return;
    std::vector<float> es, op;
    const float passo = 10.f;
    for (int i = 0; i < 400; i++) {
        anim::Panel mo = fechar ? anim::PanelOut(i * passo) : anim::PanelIn(i * passo);
        es.push_back(mo.scale); op.push_back(mo.fade);
        if (mo.done) break;
    }
    if (es.size() < 2) { es.push_back(es.empty() ? 1.f : es.back()); op.push_back(op.empty() ? 1.f : op.back()); }
    RECT wr; GetWindowRect(g_wnd, &wr);
    float cx = (wr.right - wr.left) / 2.f, cy = (wr.bottom - wr.top) / 2.f;
    ui::GpuMotionAnim(g_s, cx, cy, es, op, passo);
    if (g_back) backdrop::FadeAnim(g_back, cx, cy, es, op, passo);
}

void Esconde() {
    Log(L"siri: painel escondido (%d quadros, %d com o texto; desenho médio %.2f ms, máx %.1f ms; intervalo máx %.0f ms, %d acima de 25 ms)",
        g_med.n, g_med.cont, g_med.n ? g_med.soma / g_med.n : 0.0, g_med.max, g_med.gapMax, g_med.longos);
    g_med = {};
    g_closing = false;
    ui::FrameClock(g_wnd, WM_SIRI_FRAME, false);
    ShowWindow(g_wnd, SW_HIDE);
    if (g_back) ShowWindow(g_back, SW_HIDE);
}

void Fecha() {
    if (!g_open) return;
    voz::Parar();
    g_open = false; g_busy = false;
    g_num++;  // a resposta que ainda vem é descartada
    KillTimer(g_wnd, T_PONTOS);
    KillTimer(g_wnd, T_ORB);
    ResetVoiceText();
    if (anim::reduceMotion) { Esconde(); return; }
    g_closing = true; g_closeAt = anim::Now();
    MolaNoCompositor(true);
    ui::FrameClock(g_wnd, WM_SIRI_FRAME, true);
}

void Copia() {
    if (g_busy || g_a.empty() || !OpenClipboard(g_wnd)) return;
    EmptyClipboard();
    size_t n = (g_a.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n)) {
        if (void* d = GlobalLock(g)) { memcpy(d, g_a.c_str(), n); GlobalUnlock(g); if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g); }
        else GlobalFree(g);
    }
    CloseClipboard();
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIRI_FIM: {
        std::wstring* r = (std::wstring*)l;
        if ((int)w == g_num && g_open) {
            g_erro = r->size() > 1 && (*r)[0] == L'\x1';
            g_a = g_erro ? r->substr(1) : *r;
            if (!g_erro && !g_q.empty() && !g_a.empty()) {
                g_history.emplace_back(g_q, g_a);
                if (g_history.size() > 4) g_history.erase(g_history.begin());
            }
            g_busy = false; g_scroll = 0;
            g_answerAt = anim::Now();
            KillTimer(h, T_PONTOS); KillTimer(h, T_ORB);
            Paint();  // a resposta entra e é revelada aos poucos
            ui::FrameClock(h, WM_SIRI_FRAME, true);
        }
        delete r;
        return 0;
    }
    case WM_LBUTTONUP: {  // o microfone do campo
        float sc = Sc();
        float x = GET_X_LPARAM(l) / sc - M, y = GET_Y_LPARAM(l) / sc - M;
        Log(L"siri: clique em %.0f,%.0f (campo %d, microfone %.0f,%.0f-%.0f,%.0f)", x, y, g_entrada, g_mic.left, g_mic.top, g_mic.right, g_mic.bottom);
        if (g_entrada && x >= g_mic.left && x <= g_mic.right && y >= g_mic.top && y <= g_mic.bottom) {
            if (voz::Ouvindo()) {
                voz::Parar();
                g_texto = g_voiceTarget;
                g_voiceShown = g_voiceTarget.size();
            } else {
                g_texto.clear(); ResetVoiceText();
                voz::Ouvir(h, WM_SIRI_VOZ);
                ui::FrameClock(h, WM_SIRI_FRAME, true);
            }
            Paint();
        }
        return 0;
    }
    case WM_SIRI_VOZ: {  // voz.cpp: hipótese word-by-word, resultado final ou aviso acionável
        std::unique_ptr<voz::Evento> evento((voz::Evento*)l);
        if (!evento || !voz::SessaoAtual(evento->geracao) || !g_open || !g_entrada) return 0;
        const std::wstring& t = evento->texto;
        if (w == voz::V_PARCIAL) { SetVoiceTarget(t); Paint(); }
        else if (w == voz::V_FINAL) {
            if (!t.empty()) { std::wstring q = t; siri::Perguntar(q, g_teste); }  // como a Siri: falou, perguntou
            else Paint();
        } else {  // erro: aparece no painel, em vermelho, sem manter uma hipótese antiga
            ResetVoiceText();
            g_entrada = false; g_q.clear(); g_a = t; g_erro = true; g_answerAt = anim::Now();
            KillTimer(h, T_CURSOR); KillTimer(h, T_ORB);
            ui::FrameClock(h, WM_SIRI_FRAME, true);
            Paint();
        }
        return 0;
    }
    case WM_SIRI_FRAME: {
        ui::FrameAck(h, WM_SIRI_FRAME);
        double now = anim::Now();
        if (g_closing) {  // a mola de fechar é do compositor
            if (anim::PanelOut(now - g_closeAt).done) Esconde();
            return 0;
        }
        {   // medição dos quadros (no log ao esconder): quanto cada um custa e o intervalo entre eles
            LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
            bool cont = ConteudoMexe(now);
            if (cont) Paint();
            QueryPerformanceCounter(&t1);
            double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
            static double ultimo;
            double gap = ultimo > 0 ? now - ultimo : 0; ultimo = now;
            g_med.n++; g_med.soma += ms; g_med.max = std::max(g_med.max, ms); if (cont) g_med.cont++;
            if (gap > 0 && gap < 500) { g_med.gapMax = std::max(g_med.gapMax, gap); if (gap > 25) g_med.longos++; }
        }
        if (!Animando(now)) ui::FrameClock(h, WM_SIRI_FRAME, false);
        return 0;
    }
    case WM_NCHITTEST: {  // só o painel pega o clique; a folga externa deixa passar
        POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT wr; GetWindowRect(h, &wr);
        float sc = Sc(); int mpx = (int)std::lround(M * sc);
        return pt.x >= wr.left + mpx && pt.x < wr.right - mpx && pt.y >= wr.top + mpx && pt.y < wr.bottom - mpx ? HTCLIENT : HTTRANSPARENT;
    }
    case WM_TIMER: if (w == 9) { KillTimer(h, 9); Fecha(); return 0; }
        if (w == T_CURSOR) { g_cursorOn = !g_cursorOn; if (g_entrada) Paint(); else KillTimer(h, T_CURSOR); return 0; }
        if (w == T_ORB) { if (g_busy) Paint(); else KillTimer(h, T_ORB); return 0; }
        if (w == T_PONTOS) { g_pontos++; Paint(); } return 0;
    case WM_MOUSEWHEEL: g_scroll -= GET_WHEEL_DELTA_WPARAM(w) / 120.f * 48; Paint(); return 0;
    case WM_CHAR:
        { static int n; if (n++ < 3) Log(L"siri: tecla %u (aberta %d, pensando %d, campo %d)", (unsigned)w, g_open, g_busy, g_entrada); }
        if (!g_open || g_busy) return 0;
        if (voz::Ouvindo()) { voz::Parar(); g_texto = g_voiceTarget; g_voiceShown = g_texto.size(); }
        if (w == 13) {  // Enter: pergunta
            if (g_entrada && !g_texto.empty()) { std::wstring q = g_texto; siri::Perguntar(q, g_teste); }
            return 0;
        }
        if (w == 8) { if (g_entrada && !g_texto.empty()) { g_texto.pop_back(); g_cursorOn = true; Paint(); } return 0; }
        if (w >= 32 && w != 127 && !(GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0)) {
            if (!g_entrada) { g_entrada = true; g_texto.clear(); g_q.clear(); g_a.clear(); g_scroll = 0; }  // digitou depois da resposta: outra pergunta
            if (g_texto.size() < 2000) g_texto += (wchar_t)w;
            g_cursorOn = true; SetTimer(h, T_CURSOR, 530, nullptr);
            Paint();
        }
        return 0;
    case WM_KEYDOWN:
        if (w == 'V' && GetKeyState(VK_CONTROL) < 0 && !g_busy && OpenClipboard(h)) {  // colar no campo
            if (voz::Ouvindo()) { voz::Parar(); g_texto = g_voiceTarget; g_voiceShown = g_texto.size(); }
            if (HANDLE cb = GetClipboardData(CF_UNICODETEXT)) {
                if (auto* p = (const wchar_t*)GlobalLock(cb)) {
                    std::wstring t = p; GlobalUnlock(cb);
                    for (auto& c : t) if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
                    if (!g_entrada) { g_entrada = true; g_texto.clear(); g_q.clear(); g_a.clear(); }
                    g_texto += t.substr(0, 2000 - std::min<size_t>(2000, g_texto.size()));
                }
            }
            CloseClipboard();
            Paint();
            return 0;
        }
        if (w == VK_ESCAPE) Fecha();
        else if (w == 'C' && GetKeyState(VK_CONTROL) < 0) Copia();
        else if (w == VK_DOWN) { g_scroll += 40; Paint(); }
        else if (w == VK_UP) { g_scroll -= 40; Paint(); }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && g_open && !g_teste) {
            wchar_t c[64] = {}; if (l) GetClassNameW((HWND)l, c, 64);
            Log(L"siri: perdeu a frente para %ls; fecha", c[0] ? c : L"(nenhuma)");
            Fecha();
        }
        return 0;
    case WM_CLOSE: Fecha(); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
LRESULT CALLBACK BackProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(h, m, w, l);
}

bool Ready() {
    if (g_wnd && IsWindow(g_wnd)) return true;
    HINSTANCE hi = shell::inst;
    WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.hInstance = hi; wc.lpszClassName = L"ShellSiri"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    WNDCLASSW bc{}; bc.lpfnWndProc = BackProc; bc.hInstance = hi; bc.lpszClassName = L"ShellSiriFundo";
    RegisterClassW(&bc);
    g_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Siri", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);
    g_back = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, bc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);
    if (!g_wnd || !g_back) { Log(L"siri: janela não criada (%lu)", GetLastError()); return false; }
    g_glass = backdrop::Attach(g_back);
    if (!g_glass) { DestroyWindow(g_back); g_back = nullptr; }
    apps::ours.push_back(g_wnd); if (g_back) apps::ours.push_back(g_back);
    g_s.hwnd = g_wnd;
    g_tfBar = ui::Format(22.f, DWRITE_FONT_WEIGHT_NORMAL);
    g_tfA = ui::Format(17.f, DWRITE_FONT_WEIGHT_NORMAL);
    for (auto* f : { g_tfBar, g_tfA }) if (f) f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    return true;
}

}  // namespace

bool siri::Pronta() {
    const auto& provs = siri::Provedores();
    int p = _wtoi(shell::Setting(L"siri_provedor", L"0").c_str());
    if (p <= 0 || p >= (int)provs.size()) return false;
    return !provs[p].precisaChave || GetFileAttributesW(siri::ArquivoChave(p).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// mostra o painel (a mola de abrir); já aberto, fica onde está e só muda o conteúdo
static void MostraPainel(bool teste) {
    if (g_open && IsWindowVisible(g_wnd)) {
        Paint();
        ui::FrameClock(g_wnd, WM_SIRI_FRAME, true);
        return;
    }
    // no alto do monitor do ponteiro, centralizado (onde a Siri do Mac aparece... e onde o Spotlight estava)
    // alinhada ao Spotlight: o mesmo monitor (o do ponteiro), o mesmo centro e o topo do painel na altura do campo dele
    float sc = Sc();
    W = spotlight::LarguraCampo();
    int wpx = (int)std::lround((W + 2 * M) * sc), hpx = (int)std::lround((BAR_H + 2 * M) * sc);
    RECT sp = spotlight::Lugar();
    int x = (sp.left + sp.right - wpx) / 2, y = sp.top - (int)std::lround(M * sc);
    SetWindowPos(g_wnd, HWND_TOPMOST, x, y, wpx, hpx, SWP_NOACTIVATE);
    if (g_back) SetWindowPos(g_back, g_wnd, x, y, wpx, hpx, SWP_NOACTIVATE);
    g_open = true; g_closing = false; g_openAt = anim::Now(); g_answerAt = 0; g_pecasW = -1; g_pecasH = -1; g_pecasBarH = -1;
    if (g_glass) backdrop::Fade(g_back, 0, 0.94f, wpx / 2.f, hpx / 2.f);  // nasce invisível e um pouco menor: a mola leva até o tamanho
    ui::GpuMotion(g_s, 0.94f, wpx / 2.f, hpx / 2.f, 0);
    Paint();
    MolaNoCompositor(false);
    if (g_back) ShowWindow(g_back, SW_SHOWNOACTIVATE);
    ShowWindow(g_wnd, teste ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (teste) SetTimer(g_wnd, 9, 8000, nullptr);
    else { shell::LiberaFrente(); SetForegroundWindow(g_wnd); SetFocus(g_wnd); }
    ui::FrameClock(g_wnd, WM_SIRI_FRAME, true);  // a mola de abrir e o campo enquanto a Siri escuta
}

void siri::Abrir(bool teste) {  // o ícone da barra: o painel com o campo para digitar
    if (!Ready()) return;
    if (g_open && g_entrada) { Fecha(); return; }  // clicar de novo fecha
    g_teste = teste;
    g_entrada = true; g_texto.clear(); ResetVoiceText(); g_q.clear(); g_a.clear(); g_busy = false; g_erro = false; g_scroll = 0;
    KillTimer(g_wnd, T_ORB);
    g_num++;
    g_cursorOn = true;
    MostraPainel(teste);
    SetTimer(g_wnd, T_CURSOR, 530, nullptr);
}

bool siri::Aberta() { return g_open; }

void siri::Perguntar(const std::wstring& q, bool teste) {
    if (q.empty() || !Ready()) return;
    g_teste = teste;
    if (voz::Ouvindo()) voz::Parar();
    ResetVoiceText();
    std::wstring memoria;
    if (TrataMemoria(q, memoria)) {
        g_entrada = false; g_texto.clear(); g_q = q; g_a = memoria; g_busy = false; g_erro = false; g_scroll = 0;
        g_answerAt = anim::Now(); ++g_num;
        KillTimer(g_wnd, T_CURSOR); KillTimer(g_wnd, T_PONTOS); KillTimer(g_wnd, T_ORB);
        MostraPainel(teste); g_answerAt = anim::Now(); Paint(); ui::FrameClock(g_wnd, WM_SIRI_FRAME, true);
        return;
    }
    std::wstring acao;
    if (TrataAcao(q, acao)) {
        g_entrada = false; g_texto.clear(); g_q = q; g_a = acao; g_busy = false; g_erro = false; g_scroll = 0;
        g_answerAt = anim::Now(); ++g_num;
        KillTimer(g_wnd, T_CURSOR); KillTimer(g_wnd, T_PONTOS); KillTimer(g_wnd, T_ORB);
        MostraPainel(teste); g_answerAt = anim::Now(); Paint(); ui::FrameClock(g_wnd, WM_SIRI_FRAME, true);
        return;
    }
    const std::wstring historico = HistoricoRecente();
    g_entrada = false; g_texto.clear();
    KillTimer(g_wnd, T_CURSOR);
    g_q = q; g_a.clear(); g_busy = true; g_erro = false; g_scroll = 0; g_pontos = 0;
    g_answerAt = 0;
    int num = ++g_num;
    MostraPainel(teste);
    SetTimer(g_wnd, T_PONTOS, 420, nullptr);
    SetTimer(g_wnd, T_ORB, 33, nullptr);  // o orbe continua fluido durante a espera de rede
    HWND to = g_wnd;
    std::thread([q, historico, num, to] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool erro = false;
        std::wstring r = Pergunta(q, historico, erro, num);
        auto* res = new std::wstring((erro ? L"\x1" : L"") + r);
        if (!PostMessageW(to, WM_SIRI_FIM, (WPARAM)num, (LPARAM)res)) delete res;  // janela já fechada: não vaza
        CoUninitialize();
    }).detach();
}
