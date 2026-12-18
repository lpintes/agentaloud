// Testy pre model/ a proto/.  Vlastny maly runner, ziadny Catch2 -- pri
// pocte testov, ktore tu su, by kniznica pridala zavislost za pohodlie.
//
// Tri druhy testov a kazdy ma iny ucel; pletenie dokopy je to, co robi
// testy neuzitocnymi:
//
//   1. ARITMETIKA (synteticke vstupy).  Overuje moje vlastne pocty --
//      mapu rozsahov, posuny pri zbaleni, navigaciu.  Vstup si tu vymysliet
//      SMIEM, lebo sa netestuje format, ale scitanie.
//
//   2. FIXTURY (tests/fixtures/*.jsonl).  Zachyteny realny stream, zbaveny
//      volatilnych poli, zafixovany v repozitari.  Vstup si tu vymysliet
//      NESMIEM: rucne napisana fixtura by testovala moju predstavu o formate.
//      Vyroba: python tools/make_fixtures.py
//
//      Jedna z nich, thinking.jsonl, je ZAMRZNUTA -- make_fixtures.py ju
//      nepise a pregenerovat sa uz neda, lebo CLI prestalo posielat text
//      premyslania.  Viz TestFixtureThinking.
//
//      Jedna z nich, disk.jsonl, nie je stream: je to SUBOR SESSION, ktory
//      CLI vedie v ~/.claude/projects, teda ten format, z ktoreho sa obnovuje
//      historia po --resume.  Su to dva rozne formaty (viz kKnownDiskOnlyTypes
//      nizsie) a bez nej by tu cestu testoval len soak -- teda nikto, kto ho
//      nepusta.
//
//   3. SOAK (sukromny korpus, mimo repozitara).  Netvrdi ocakavane hodnoty,
//      len invarianty, a hlasi neznama typy zaznamov.  Zapina sa premennou
//      AGENTALOUD_CORPUS a bezi rucne.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "app_name.h"
#include "i18n/i18n.h"
#include "model/background.h"
#include "model/bookmarks.h"
#include "model/history.h"
#include "model/file_refs.h"
#include "model/links.h"
#include "model/code.h"
#include "model/headings.h"
#include "model/lists.h"
#include "model/tables.h"
#include "model/transcript.h"
#include "model/utf.h"
#include "proto/claude/ask.h"
#include "proto/claude/control.h"
#include "proto/claude/events.h"
#include "proto/jsonl.h"
#include "proto/claude/sessions.h"
#include "proto/claude/translate.h"
#include "proto/codex/steers.h"
#include "proto/codex/threads.h"
#include "proto/codex/translate.h"
#include "proto/elicitation.h"
#include "model/form.h"
#include "arguments.h"
#include "recent_folders.h"
#include "session_names.h"
#include "settings.h"
#include "tone.h"
#include "update.h"
#include "version.h"

namespace {

int gChecks = 0;
int gFailures = 0;
const char* gCurrentTest = "";

void Fail(const char* file, int line, const std::string& message) {
  ++gFailures;
  std::printf("  ZLYHALO  %s\n    %s:%d  %s\n", gCurrentTest, file, line,
              message.c_str());
}

#define CHECK(condition)                                              \
  do {                                                                \
    ++gChecks;                                                        \
    if (!(condition)) Fail(__FILE__, __LINE__, #condition);           \
  } while (0)

#define CHECK_EQ(actual, expected)                                    \
  do {                                                                \
    ++gChecks;                                                        \
    if (!((actual) == (expected))) {                                  \
      Fail(__FILE__, __LINE__,                                        \
           std::string(#actual) + " != " + #expected);                \
    }                                                                 \
  } while (0)

#define TEST(name) gCurrentTest = name

// ---------------------------------------------------------------- pomocne

std::vector<proto::Json> ReadJsonl(const std::string& path, bool* ok) {
  std::vector<proto::Json> records;
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    *ok = false;
    return records;
  }
  *ok = true;
  std::string line;
  while (std::getline(file, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    proto::Json record;
    std::string error;
    if (proto::ParseLine(line, &record, &error)) records.push_back(record);
  }
  return records;
}

std::map<model::BlockKind, size_t> CountKinds(const model::Transcript& t) {
  std::map<model::BlockKind, size_t> counts;
  for (const model::Block& block : t.blocks()) ++counts[block.kind];
  return counts;
}

// Kazdy blok, ktory vznikol zo zaznamu CLI, ma kotvu pre trvalu zalozku
// (claude-gui-lkk.7.12), a dvojica druh + kotva urcuje prave jeden blok.
// Druh patri do kluca, lebo Codex da volaniu aj vysledku to iste id.
// Vracia pocet blokov s kotvou, aby test vedel, ze nekontroloval prazdno.
size_t CheckAnchors(const model::Transcript& t, const char* file, int line) {
  std::set<std::pair<model::BlockKind, std::string>> seen;
  for (const model::Block& block : t.blocks()) {
    switch (block.kind) {
      case model::BlockKind::UserPrompt:
      case model::BlockKind::AssistantText:
      case model::BlockKind::Thinking:
      case model::BlockKind::ToolUse:
      case model::BlockKind::ToolResult:
        break;
      default:
        continue;
    }
    if (block.sourceId.empty()) {
      Fail(file, line, "blok bez kotvy: " + model::Utf8FromUtf16(block.summary));
      continue;
    }
    if (!seen.insert({block.kind, block.sourceId}).second) {
      Fail(file, line, "kotva dvakrat: " + block.sourceId);
    }
  }
  return seen.size();
}

// Prehra cely zaznam a po KAZDOM zazname skontroluje invarianty -- rozbita
// mapa rozsahov sa tak pripne na konkretnu udalost, nie na koniec suboru.
bool Replay(const std::vector<proto::Json>& records, model::Transcript* into,
            std::string* problem) {
  for (const proto::Json& record : records) {
    into->Append(proto::TranslateRecord(record));
    if (!into->CheckInvariants(problem)) return false;
  }
  return true;
}

template <typename T>
std::vector<T> EventsOf(const std::vector<agent::Event>& events) {
  std::vector<T> out;
  for (const agent::Event& event : events) {
    if (const T* found = std::get_if<T>(&event)) out.push_back(*found);
  }
  return out;
}

// ------------------------------------------------------------ 1. aritmetika

void TestUtfRoundTrip() {
  TEST("utf: tam a spat");
  const std::string cases[] = {
      "",
      "plain ascii",
      "prihláška, ďakujem, žltučký kôň",
      "\xF0\x9F\x94\x8A",              // U+1F50A, teda surogatovy par
      "pred\xFF" "po",                 // neplatny bajt -> U+FFFD
  };
  for (const std::string& text : cases) {
    const std::wstring wide = model::Utf16FromUtf8(text);
    const std::string back = model::Utf8FromUtf16(wide);
    if (text.find('\xFF') == std::string::npos) {
      CHECK_EQ(back, text);
    } else {
      // Neplatny bajt sa nahradi, takze rovnost neplati -- ale nesmie sa
      // stratit nic okolo neho.
      CHECK(back.find("pred") != std::string::npos);
      CHECK(back.find("po") != std::string::npos);
    }
  }
  CHECK_EQ(model::Utf16FromUtf8("\xF0\x9F\x94\x8A").size(), size_t{2});
}

// Katalog textov.  Jazyk je globalny stav, takze test ho na konci vrati na
// slovencinu -- na nej stoja kontroly textu vo vsetkych testoch za nim.
void TestCatalog() {
  TEST("i18n: mnozne cislo, jazyk, UTF-8");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  CHECK(i18n::Count(i18n::Plural::kLines, 0) == L"0 riadkov");
  CHECK(i18n::Count(i18n::Plural::kLines, 1) == L"1 riadok");
  CHECK(i18n::Count(i18n::Plural::kLines, 2) == L"2 riadky");
  CHECK(i18n::Count(i18n::Plural::kLines, 4) == L"4 riadky");
  CHECK(i18n::Count(i18n::Plural::kLines, 5) == L"5 riadkov");
  // Slovencina sa riadi celym cislom, nie poslednou cifrou: 22 riadkov.
  CHECK(i18n::Count(i18n::Plural::kLines, 22) == L"22 riadkov");

  i18n::SetLanguage(i18n::Lang::kEnglish);
  CHECK(i18n::Count(i18n::Plural::kLines, 0) == L"0 lines");
  CHECK(i18n::Count(i18n::Plural::kLines, 1) == L"1 line");
  CHECK(i18n::Count(i18n::Plural::kLines, 3) == L"3 lines");

  i18n::Lang lang = i18n::Lang::kSlovak;
  CHECK(i18n::ParseLanguage("en", &lang) && lang == i18n::Lang::kEnglish);
  CHECK(i18n::ParseLanguage("sk", &lang) && lang == i18n::Lang::kSlovak);
  CHECK(!i18n::ParseLanguage("SK", &lang));
  CHECK(!i18n::ParseLanguage("", &lang));
  CHECK_EQ(std::string(i18n::LanguageCode(i18n::Lang::kEnglish)), "en");

  // Pocet tvarov kazdeho cisla musi sediet s pravidlom jazyka.  Prekladac to
  // nevynuti: P je variadicke a tvar navyse alebo menej sa prelozi.
  for (const i18n::Lang lang : i18n::Languages()) {
    for (size_t id = 0; id < static_cast<size_t>(i18n::Plural::kCount); ++id) {
      CHECK_EQ(i18n::PluralFormsGiven(lang, static_cast<i18n::Plural>(id)),
               i18n::PluralFormCount(lang));
    }
  }

  // Katalog pre proto/ ide do UTF-8 vlastnym kodovacom; musi sa zhodovat
  // s tym, ktorym model/ cita protokol.
  const std::wstring wide = L"plánovanie — „x“ \U0001F50A";
  CHECK_EQ(i18n::Utf8(wide), model::Utf8FromUtf16(wide));

  // Nazov rezimu je aj kluc: F1 vyhadzuje rezim, ktoreho nazov uz vypisal,
  // takze default a manual (ten isty rezim pod dvoma slovami CLI) musia mat
  // rovnaky nazov v kazdom jazyku.  Adapter sklada nazvy v jazyku, ktory
  // plati v case volania.
  for (const i18n::Lang lang : i18n::Languages()) {
    i18n::SetLanguage(lang);
    const agent::Capabilities claude = proto::ClaudeCapabilities();
    const agent::Mode* normal = agent::FindMode(claude, "default");
    const agent::Mode* manual = agent::FindMode(claude, "manual");
    CHECK(normal != nullptr && manual != nullptr &&
          normal->label == manual->label);
  }
  i18n::SetLanguage(i18n::Lang::kEnglish);
  CHECK_EQ(agent::FindMode(proto::ClaudeCapabilities(), "plan")->label,
           std::string("planning"));
  CHECK_EQ(agent::FindMode(proto::codex::CodexCapabilities(), "read-only")
               ->label,
           std::string("read only"));

  i18n::SetLanguage(i18n::Lang::kSlovak);
}

void TestClearCommand() {
  TEST("agent: /clear sa rozpozna aj s menom, /clearer nie");
  std::string name = "x";
  CHECK(agent::ParseClearCommand("/clear", &name));
  CHECK_EQ(name, std::string());
  // F4 vklada "/clear " s medzerou, lebo prikaz berie meno.
  CHECK(agent::ParseClearCommand("  /clear \r\n", &name));
  CHECK_EQ(name, std::string());
  CHECK(agent::ParseClearCommand("/clear  nova uloha \n", &name));
  CHECK_EQ(name, std::string("nova uloha"));
  CHECK(agent::ParseClearCommand("/clear\tmeno", &name));
  CHECK_EQ(name, std::string("meno"));
  CHECK(!agent::ParseClearCommand("/clearer", &name));
  CHECK(!agent::ParseClearCommand("/compact", &name));
  CHECK(!agent::ParseClearCommand("prosim /clear", &name));
  CHECK(!agent::ParseClearCommand("", &name));

  // Codex ho ma v zozname F4 a odmieta ho mimo pokoja; Claude nie.
  const agent::SlashCommand clear = proto::codex::ClearCommand();
  CHECK(clear.name == "clear" && !clear.argumentHint.empty() &&
        !clear.description.empty());
  CHECK(proto::codex::CodexCapabilities().clearOnlyWhenIdle);
  CHECK(proto::codex::CodexCapabilities().slashCommands);
  CHECK(!proto::ClaudeCapabilities().clearOnlyWhenIdle);
}

void TestRangeMap() {
  TEST("transcript: mapa rozsahov pri zbaleni a rozbaleni");
  model::Transcript transcript;
  std::string problem;

  const model::Edit first = transcript.AppendUserPrompt(L"prvy prompt");
  CHECK_EQ(first.start, size_t{0});
  CHECK_EQ(first.removed, size_t{0});
  CHECK_EQ(first.inserted, std::wstring(L"ja: prvy prompt\n"));

  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "rozmyslam\nna dvoch riadkoch"},
      {"type": "text", "text": "odpoved"},
      {"type": "tool_use", "id": "toolu_1", "name": "Bash",
       "input": {"command": "echo ahoj"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{4});

  // Mechanika je zbalena, obsah nie -- a nie podla dlzky.
  CHECK(transcript.blocks()[1].collapsed);   // thinking
  CHECK(!transcript.blocks()[2].collapsed);  // assistant text
  CHECK(transcript.blocks()[3].collapsed);   // tool_use

  const size_t lengthBefore = transcript.Text().size();
  const size_t startOfLast = transcript.blocks()[3].start;

  // Rozbalenie thinkingu posunie vsetko za nim presne o rozdiel.
  const model::Edit expand = transcript.SetCollapsed(1, false);
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(expand.start, transcript.blocks()[1].start);
  const ptrdiff_t shift = static_cast<ptrdiff_t>(expand.inserted.size()) -
                          static_cast<ptrdiff_t>(expand.removed);
  CHECK_EQ(transcript.Text().size(),
           static_cast<size_t>(static_cast<ptrdiff_t>(lengthBefore) + shift));
  CHECK_EQ(transcript.blocks()[3].start,
           static_cast<size_t>(static_cast<ptrdiff_t>(startOfLast) + shift));

  // A zbalenie spat vrati presne povodny stav.
  transcript.SetCollapsed(1, true);
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.Text().size(), lengthBefore);
  CHECK_EQ(transcript.blocks()[3].start, startOfLast);

  // Zbalenie uz zbaleneho nie je zmena, takze nesmie vyrobit ziadnu upravu.
  CHECK(transcript.SetCollapsed(1, true).empty());
}

// Ctrl+S: do suboru ide cely obsah, nie to, co je vidno -- zbaleny blok je stav
// citania.  Ulozenie pritom stav citania nesmie zmenit.
void TestFullTextForFile() {
  TEST("transcript: cely text na ulozenie a bajty suboru");
  model::Transcript transcript;
  CHECK(transcript.FullText().empty());

  transcript.AppendUserPrompt(L"prvy prompt");
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "rozmyslam\nna dvoch riadkoch"},
      {"type": "text", "text": "odpoved"}
    ]}
  })")));
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_sh", "name": "Bash",
       "input": {"command": "ls -l", "description": "List files"}},
      {"type": "tool_use", "id": "toolu_rd", "name": "Read",
       "input": {"file_path": "C:\\p\\a.txt", "offset": 3}},
      {"type": "tool_use", "id": "toolu_ed", "name": "Edit",
       "input": {"file_path": "C:\\p\\a.txt", "old_string": "x",
                 "new_string": "y"}}
    ]}
  })")));
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_sh",
       "content": "a.txt\nb.txt"},
      {"type": "tool_result", "tool_use_id": "toolu_rd",
       "content": "3\tprvy\n4\tdruhy"},
      {"type": "tool_result", "tool_use_id": "toolu_ed", "content": "ok"}
    ]}
  })")));
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [{"type": "text", "text": "koniec"}]}
  })")));
  CHECK(transcript.blocks()[1].collapsed);
  const std::wstring visible = transcript.Text();

  // Ziadne "rozbalene", nadpis volania ma cely prikaz ci cestu a pole s tou
  // istou hodnotou sa pod nim neopakuje, vystup pod holym "vystup:" a pred
  // promptom a odpovedou prazdny riadok.  Vystup Read zostava cely.
  const std::wstring full = transcript.FullText();
  CHECK_EQ(full,
           std::wstring(L"ja: prvy prompt\n"
                        L"premýšľanie:\nrozmyslam\nna dvoch riadkoch\n"
                        L"\nagent: odpoved\n"
                        L"Bash: ls -l\ndescription: List files\n"
                        L"výstup:\na.txt\nb.txt\n"
                        L"Read: C:\\p\\a.txt\noffset: 3\n"
                        L"výstup:\n3\tprvy\n4\tdruhy\n"
                        L"Edit: C:\\p\\a.txt\npôvodné:\nx\nnové:\ny\n"
                        L"zapísané\n"
                        L"\nagent: koniec\n"));
  CHECK(full.find(L"rozbalené") == std::wstring::npos);
  CHECK(visible.find(L"na dvoch riadkoch") == std::wstring::npos);
  CHECK_EQ(transcript.Text(), visible);
  CHECK(transcript.blocks()[1].collapsed);

  CHECK_EQ(model::TextFileBytes(L""), std::string("\xEF\xBB\xBF"));
  CHECK_EQ(model::TextFileBytes(L"a\nž\n\nb"),
           std::string("\xEF\xBB\xBF" "a\r\n\xC5\xBE\r\n\r\nb"));
}

void TestBlockAtAndNavigation() {
  TEST("transcript: BlockAt a navigacia po druhoch");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt A");
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "text", "text": "odpoved A"},
      {"type": "tool_use", "id": "toolu_1", "name": "Read",
       "input": {"file_path": "a.txt"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  transcript.AppendUserPrompt(L"prompt B");

  // Kazdy offset padne do nejakeho bloku a hranice sedia.
  for (size_t offset = 0; offset < transcript.Text().size(); ++offset) {
    const auto index = transcript.BlockAt(offset);
    CHECK(index.has_value());
    const model::Block& block = transcript.blocks()[*index];
    CHECK(offset >= block.start && offset < block.start + block.length);
  }

  const auto nextPrompt =
      transcript.NextOfKind(0, model::BlockKind::UserPrompt);
  CHECK(nextPrompt.has_value());
  CHECK_EQ(*nextPrompt, size_t{3});  // preskoci ten, v ktorom kurzor stoji

  // Dozadu z vnutra bloku sa ide na zaciatok toho bloku, nie za neho: kurzor
  // tam este nebol, takze je to pohyb dozadu. Preskocit ho by znamenalo, ze
  // posledny blok sa z konca prepisu neda dosiahnut vobec.
  const auto previousPrompt = transcript.PreviousOfKind(
      transcript.Text().size() - 1, model::BlockKind::UserPrompt);
  CHECK(previousPrompt.has_value());
  CHECK_EQ(*previousPrompt, size_t{3});
  // Az zo zaciatku toho isteho bloku sa ide dalej -- inak by klavesa vracala
  // donekonecna to iste miesto.
  const auto beforeThat = transcript.PreviousOfKind(
      transcript.blocks()[3].start, model::BlockKind::UserPrompt);
  CHECK(beforeThat.has_value());
  CHECK_EQ(*beforeThat, size_t{0});

  // Ctrl+End a potom 'A': kurzor stoji za vsetkym, takze predchadzajuca
  // odpoved je ta posledna, nie predposledna.
  const auto lastPrompt = transcript.PreviousOfKind(
      transcript.Text().size(), model::BlockKind::UserPrompt);
  CHECK(lastPrompt.has_value());
  CHECK_EQ(*lastPrompt, size_t{3});

  // Ziadny dalsi nastroj za poslednym blokom.
  CHECK(!transcript
             .NextOfKind(transcript.Text().size() - 1,
                         model::BlockKind::ToolUse)
             .has_value());
}

void TestControlCharactersNeverReachTheBuffer() {
  TEST("transcript: NUL a spol. sa do bufferu nedostanu");
  // Odmerane 6. 9. 2026 na skutocnej session: `grep -a` nad .exe vratil
  // vysledok, v ktorom bolo 19 NULov -- retazce v binarke su UTF-16LE, takze
  // kazdy druhy bajt je nula. Prepis ide do RichEditu cez EM_REPLACESEL, teda
  // ako retazec ukonceny nulou: widget vzal prvych 47 znakov z 502 a od toho
  // miesta prestala platit mapa rozsahov. Titulok to povedal, ale az potom,
  // co uz bola navigacia mimo.
  //
  // JSON escapy, nie surove bajty v zdrojaku: JSON riadiaci znak v retazci
  // nedovoli, takze surovy NUL by neprosiel uz parserom -- a v diffe ho nikto
  // neuvidi.
  model::Transcript transcript;
  proto::Json binary = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_bin",
       "content": "command-name\u0000$\u0000\u0000 function kge\u000b\u001c koniec"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(binary));

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
  const std::wstring& text = transcript.Text();
  bool clean = true;
  for (wchar_t character : text) {
    if (character == L'\n' || character == L'\t') continue;
    if (character < 0x20 || character == 0x7F) clean = false;
  }
  CHECK(clean);
  // Nezahodili sa: su vidiet, a teda aj pocut -- "\x00" precita citacka ako
  // 'spatna lomka x nula nula', samotny znak ako nic. Tichy vypadok znakov
  // z vystupu je ta ista trieda chyby ako to, co sa opravovalo.
  CHECK(text.find(L"\\x00") != std::wstring::npos);
  CHECK(text.find(L"\\x0b") != std::wstring::npos);
  CHECK(text.find(L"\\x1c") != std::wstring::npos);
  // A obsah okolo nich zostal.
  CHECK(text.find(L"command-name") != std::wstring::npos);
  CHECK(text.find(L"koniec") != std::wstring::npos);
  // A po prvom NULe uz text nekonci -- prave v tom bola ta chyba: retazec
  // ukonceny nulou je kratsi nez retazec, ktoreho dlzku drzi model.
  CHECK_EQ(std::wstring(text.c_str()).size(), text.size());

  // To iste pre prompt: do editacneho pola sa da vlozit text odkial-kolvek.
  // Znaky sa skladaju po jednom a nie escapmi, aby bolo v zdrojaku vidiet,
  // ktore to su.
  model::Transcript typed;
  std::wstring pasted = L"prvy";
  pasted.push_back(0x0D);  // osamotene CR: zlom riadku, nie znak na zahodenie
  pasted += L"druhy";
  pasted.push_back(0x0B);  // VT: pre RichEdit zlom riadku, pre model nie
  pasted += L" treti";
  typed.AppendUserPrompt(pasted);
  CHECK(typed.CheckInvariants(&problem));
  CHECK_EQ(typed.Text().find(static_cast<wchar_t>(0x0B)), std::wstring::npos);
  CHECK(typed.Text().find(L"\\x0b") != std::wstring::npos);
  // Poradie NormalizeNewlines a EscapeControls rozhoduje prave o tomto: keby
  // sa riadiace znaky vypisovali skor, osamotene CR by skoncilo ako "\x0d"
  // namiesto toho, aby sa stalo zlomom riadku.
  CHECK(typed.Text().find(L"prvy\ndruhy") != std::wstring::npos);
}

void TestErrorNavigationAndFirstLine() {
  TEST("transcript: klavesa ! a riadok, na ktorom kurzor pristane");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt");
  // Vysledok nastroja s is_error: chyba, ktora nie je vlastnym druhom bloku.
  proto::Json failed = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_1", "is_error": true,
       "content": "prvy riadok\ndruhy riadok\ntreti riadok"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(failed));
  proto::Json denied = proto::Json::parse(R"({
    "type": "system", "subtype": "permission_denied",
    "tool_name": "Bash", "tool_input": {"command": "rm -rf /"}
  })");
  transcript.Append(proto::TranslateRecord(denied));

  // Predikat, ktory pouziva ui::SessionPane::Navigate pre 'e' / 'E'.
  const model::Transcript::BlockPredicate trouble =
      [](const model::Block& block) {
        return block.isError ||
               block.kind == model::BlockKind::PermissionDenied;
      };
  CHECK_EQ(transcript.blocks().size(), size_t{3});
  const auto firstTrouble = transcript.NextWhere(0, trouble);
  CHECK(firstTrouble.has_value());
  CHECK_EQ(*firstTrouble, size_t{1});  // chybny vysledok, nie zamietnutie
  // Zamietnutie je druha chyba, hoci nema is_error -- prave preto je to
  // predikat a nie druh bloku.
  const auto secondTrouble =
      transcript.NextWhere(transcript.blocks()[1].start, trouble);
  CHECK(secondTrouble.has_value());
  CHECK_EQ(*secondTrouble, size_t{2});
  // Z konca prepisu je najblizsia chyba dozadu to zamietnutie, na ktorom
  // kurzor stoji -- kurzor je za nim, nie na jeho zaciatku.
  const auto lastTrouble =
      transcript.PreviousWhere(transcript.Text().size(), trouble);
  CHECK(lastTrouble.has_value());
  CHECK_EQ(*lastTrouble, size_t{2});
  const auto troubleBefore =
      transcript.PreviousWhere(transcript.blocks()[2].start, trouble);
  CHECK(troubleBefore.has_value());
  CHECK_EQ(*troubleBefore, size_t{1});

  // FirstLine je presne to, co je v bufferi po zaciatok prveho zlomu -- to,
  // co by citatel pocul, keby na ten riadok prisiel sipkou sam.
  for (size_t i = 0; i < transcript.blocks().size(); ++i) {
    const std::wstring line = transcript.FirstLine(i);
    CHECK(line.find(L'\n') == std::wstring::npos);
    CHECK_EQ(transcript.Text().substr(transcript.blocks()[i].start,
                                      line.size()),
             line);
  }
  CHECK_EQ(transcript.FirstLine(0), std::wstring(L"ja: prompt"));

  // Rozbalenim sa riadok zmeni, a FirstLine to musi ukazat -- inak by skok
  // ohlasil zbaleny tvar bloku, ktory je otvoreny.
  CHECK(transcript.FirstLine(1).find(L", rozbalené") == std::wstring::npos);
  transcript.SetCollapsed(1, false);
  CHECK(transcript.FirstLine(1).find(L", rozbalené") != std::wstring::npos);
}

void TestInterruptLeavesAMark() {
  TEST("transcript: prerusenie zanecha stopu, ktoru najde navigacia na chybu");
  model::Transcript transcript;
  std::string problem;
  transcript.AppendUserPrompt(L"nieco dlhe");
  proto::Json partial = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [{"type": "text", "text": "zacal som odpoved"}]}
  })");
  transcript.Append(proto::TranslateRecord(partial));
  transcript.AppendInterrupted();
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{3});

  const model::Block& mark = transcript.blocks()[2];
  CHECK(mark.kind == model::BlockKind::Interrupted);
  // Jednoriadkova; nie je za nou nic, co by sa dalo rozbalit.
  CHECK(!mark.collapsible);
  CHECK(mark.summary.find(L'\n') == std::wstring::npos);

  // Klavesa E ju musi najst -- prave tam sa praca zastavila.
  const model::Transcript::BlockPredicate trouble =
      [](const model::Block& block) {
        return block.isError ||
               block.kind == model::BlockKind::PermissionDenied;
      };
  const auto found = transcript.NextWhere(0, trouble);
  CHECK(found.has_value());
  CHECK_EQ(*found, size_t{2});

  // Ziadna predpona hovoriaceho: prerusenie nepovedal ani jeden z nich.
  CHECK_EQ(transcript.FirstLine(2), std::wstring(L"Prerušené používateľom."));
}

void TestSessionEndedKeepsStderr() {
  TEST("transcript: koniec CLI zanecha blok s jeho chybovym vystupom");
  model::Transcript transcript;
  std::string problem;
  transcript.AppendUserPrompt(L"ahoj");
  // Farba a CRLF, ako ich pise node na stderr; do bloku nesmie vojst ani
  // jedno (invarianty 4 a 8).
  transcript.Append({agent::SessionEnded{
      true, 1, "\x1b[31mError: Session ID x is already in use.\x1b[0m\r\n"}});
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{2});
  const model::Block& ended = transcript.blocks()[1];
  CHECK(ended.kind == model::BlockKind::SessionEnded);
  CHECK(ended.isError);
  // Obsah, nie mechanizmus: neda sa zbalit, cita sa cely.
  CHECK(!ended.collapsible);
  CHECK(!ended.collapsed);
  CHECK_EQ(ended.summary, std::wstring(L"Agent skončil s kódom 1."));
  CHECK_EQ(ended.body, std::wstring(L"Agent skončil s kódom 1.\n"
                                    L"Error: Session ID x is already in use."));
  CHECK_EQ(transcript.FirstLine(1), std::wstring(L"Agent skončil s kódom 1."));

  // Pad: NTSTATUS sa cita len hexa.  Prazdny stderr sa povie, inak by blok
  // vyzeral useknuty.
  model::Transcript crashed;
  crashed.Append({agent::SessionEnded{true, 0xC0000005, ""}});
  CHECK_EQ(crashed.blocks().size(), size_t{1});
  CHECK_EQ(crashed.blocks()[0].body,
           std::wstring(L"Agent skončil s kódom 0xC0000005.\n"
                        L"Na chybový výstup nenapísal nič."));

  model::Transcript lingering;
  lingering.Append({agent::SessionEnded{false, 0, "x"}});
  CHECK_EQ(lingering.blocks()[0].summary, std::wstring(L"Agent skončil."));
}

void TestSignInRequiredBlock() {
  TEST("transcript: neprihlaseny agent je jedna veta, nie dve za sebou");
  model::Transcript transcript;
  std::string problem;
  CHECK(transcript.SetAgentName(L"codex"));
  // Codex: raz z account/read pred tahom, druhy raz na konci tahu.  Medzi
  // nimi prompt -- vtedy sa to povie znova, lebo to je odpoved nan.
  transcript.Append({agent::SignInRequired{}});
  transcript.Append({agent::SignInRequired{}});
  CHECK_EQ(transcript.blocks().size(), size_t{1});
  transcript.AppendUserPrompt(L"ahoj");
  transcript.Append({agent::SignInRequired{}, agent::SignInRequired{}});
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{3});
  const model::Block& block = transcript.blocks()[2];
  CHECK(block.kind == model::BlockKind::SignInRequired);
  CHECK(block.isError);
  CHECK(!block.collapsible);
  CHECK(!model::IsMechanism(block.kind));
  CHECK_EQ(block.body, std::wstring(L"codex nie je prihlásený k účtu, takže "
                                    L"neodpovie."));
  CHECK_EQ(transcript.FirstLine(2), block.body);
}

void TestConfigHomeNamedInBlocks() {
  TEST("transcript: neprihlasenie aj koniec CLI povedia, kde ma konfiguraciu");
  model::Transcript transcript;
  std::string problem;
  CHECK(transcript.SetAgentName(L"codex"));
  transcript.SetConfigHome({L"CODEX_HOME", L"E:\\codex", true});
  transcript.Append({agent::SignInRequired{}});
  CHECK(transcript.CheckInvariants(&problem));
  const model::Block& signIn = transcript.blocks()[0];
  // Suhrn a prvy riadok zostavaju jedna veta; priecinok je druhy riadok.
  CHECK_EQ(signIn.summary, std::wstring(L"codex nie je prihlásený k účtu, "
                                        L"takže neodpovie."));
  CHECK_EQ(signIn.body,
           signIn.summary + L"\ncodex má prihlásenie a nastavenia v "
                            L"E:\\codex, ako určuje premenná CODEX_HOME.");
  CHECK_EQ(transcript.FirstLine(0), signIn.summary);

  // Za chybovym vystupom, nie pred nim: najprv to, co povedalo CLI.
  model::Transcript ended;
  CHECK(ended.SetAgentName(L"claude"));
  ended.SetConfigHome({L"CLAUDE_CONFIG_DIR", L"C:\\Users\\x\\.claude", false});
  ended.Append({agent::SessionEnded{true, 1, "boom\n"}});
  CHECK(ended.CheckInvariants(&problem));
  CHECK_EQ(ended.blocks()[0].body,
           std::wstring(L"Agent skončil s kódom 1.\nboom\n"
                        L"claude má prihlásenie a nastavenia v "
                        L"C:\\Users\\x\\.claude, lebo premenná "
                        L"CLAUDE_CONFIG_DIR nie je nastavená."));

  // Claude berie prazdnu premennu ako priecinok "" a je v nom neprihlaseny.
  model::Transcript empty;
  CHECK(empty.SetAgentName(L"claude"));
  empty.SetConfigHome({L"CLAUDE_CONFIG_DIR", L"", true});
  empty.Append({agent::SignInRequired{}});
  CHECK_EQ(empty.blocks()[0].body,
           std::wstring(L"claude nie je prihlásený k účtu, takže neodpovie.\n"
                        L"Premenná CLAUDE_CONFIG_DIR je nastavená, ale "
                        L"prázdna, takže claude nemá priečinok na "
                        L"prihlásenie a nastavenia."));
}

void TestResolveConfigHome() {
  TEST("agent: konfiguracny priecinok CLI -- nastavenie, prostredie, profil");
  const std::wstring var = L"AGENTALOUD_TEST_HOME";
  const wchar_t* profile = _wgetenv(L"USERPROFILE");
  CHECK(profile != nullptr);
  const std::wstring byDefault = std::wstring(profile) + L"\\.cli";

  _wputenv((var + L"=").c_str());  // zmaze zdedenu
  agent::ConfigHome home = agent::ResolveConfigHome({}, var, L".cli", true);
  CHECK_EQ(home.path, byDefault);
  CHECK(!home.fromVariable);
  CHECK_EQ(home.variable, var);

  agent::Program program;
  program.environment = {{L"agentaloud_test_home", L"E:\\cli"}};
  home = agent::ResolveConfigHome(program, var, L".cli", true);
  CHECK_EQ(home.path, std::wstring(L"E:\\cli"));
  CHECK(home.fromVariable);

  // Prazdna v nastaveniach: Codex ju berie ako nenastavenu, Claude nie.
  program.environment = {{var, L""}};
  home = agent::ResolveConfigHome(program, var, L".cli", true);
  CHECK_EQ(home.path, byDefault);
  CHECK(!home.fromVariable);
  home = agent::ResolveConfigHome(program, var, L".cli", false);
  CHECK(home.path.empty());
  CHECK(home.fromVariable);

  // Zdedena z prostredia appky, ked ju nastavenia nemenia.
  _wputenv((var + L"=D:\\inherited").c_str());
  home = agent::ResolveConfigHome({}, var, L".cli", true);
  CHECK_EQ(home.path, std::wstring(L"D:\\inherited"));
  CHECK(home.fromVariable);
  // Nastavenia maju prednost pred zdedenou.
  program.environment = {{var, L"E:\\cli"}};
  CHECK_EQ(agent::ResolveConfigHome(program, var, L".cli", true).path,
           std::wstring(L"E:\\cli"));
  _wputenv((var + L"=").c_str());
}

void TestToolResultsSitBehindTheirCall() {
  TEST("transcript: vysledok stoji za svojim volanim, nie na konci");
  model::Transcript transcript;
  std::string problem;
  transcript.AppendUserPrompt(L"sprav dve veci naraz");

  // Dve volania v jednej sprave -- tak Claude spusta nastroje paralelne.
  proto::Json calls = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_A", "name": "Bash",
       "input": {"command": "prve"}},
      {"type": "tool_use", "id": "toolu_B", "name": "Read",
       "input": {"file_path": "druhy.txt"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(calls));
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{3});

  // A vysledky pridu v opacnom poradi, lebo druhy nastroj skoncil skor.
  proto::Json second = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_B",
       "content": "obsah suboru\nna dvoch riadkoch"}
    ]}
  })");
  const std::vector<model::Edit> edits =
      transcript.Append(proto::TranslateRecord(second));
  CHECK_EQ(edits.size(), size_t{1});
  CHECK(transcript.CheckInvariants(&problem));

  // Vlozilo sa DOPROSTRED: uprava nezacina na konci bufferu.
  CHECK(edits[0].start < transcript.Text().size() - edits[0].inserted.size() +
                             1);
  CHECK_EQ(edits[0].removed, size_t{0});

  proto::Json first = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_A", "content": "hotovo"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(first));
  CHECK(transcript.CheckInvariants(&problem));

  // Ziadane poradie: prompt, volanie A, vysledok A, volanie B, vysledok B.
  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{5});
  CHECK_EQ(blocks[1].toolUseId, std::string("toolu_A"));
  CHECK_EQ(blocks[2].toolUseId, std::string("toolu_A"));
  CHECK(blocks[2].kind == model::BlockKind::ToolResult);
  CHECK_EQ(blocks[3].toolUseId, std::string("toolu_B"));
  CHECK_EQ(blocks[4].toolUseId, std::string("toolu_B"));
  CHECK(blocks[4].kind == model::BlockKind::ToolResult);

  // Id sa pridelili v poradi vzniku, teda NIE v poradi, v akom bloky stoja.
  // Prave to drzi zalozky a 'bloky tohto tahu' na mieste pri vkladani.
  CHECK(blocks[4].id < blocks[2].id);
  CHECK_EQ(transcript.IndexOfId(blocks[2].id).value(), size_t{2});
  CHECK_EQ(transcript.IndexOfId(blocks[4].id).value(), size_t{4});

  // Vysledok bez zodpovedajuceho volania nema kam patrit a ide na koniec.
  proto::Json orphan = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_NEEXISTUJE",
       "content": "sirota"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(orphan));
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.blocks().size(), size_t{6});
  CHECK_EQ(transcript.blocks()[5].toolUseId,
           std::string("toolu_NEEXISTUJE"));
}

void TestBookmarksSurviveCollapsing() {
  TEST("bookmarks: znacka prezije zbalenie bloku nad nou aj pod nou");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt");
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "riadok jeden\nriadok dva\nriadok tri"},
      {"type": "text", "text": "odpoved na dvoch\nriadkoch"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK_EQ(transcript.blocks().size(), size_t{3});

  // Kurzor na druhom riadku odpovede, teda vnutri bloku a nie na jeho zaciatku.
  const size_t inside = transcript.blocks()[2].start +
                        transcript.FirstLine(2).size() + 1;
  const model::Mark mark = model::MarkAt(transcript, inside);
  CHECK(mark.set);
  CHECK_EQ(mark.blockId, transcript.blocks()[2].id);
  const std::wstring line = transcript.LineAt(inside);
  CHECK_EQ(line, std::wstring(L"riadkoch"));

  // Rozbalenie premyslania nad nou posunie offsety o kus -- znacka na to nesmie
  // reagovat, lebo blok aj miesto v nom su tie iste.
  CHECK(!transcript.SetCollapsed(1, false).empty());
  const auto moved = model::OffsetOf(transcript, mark);
  CHECK(moved.has_value());
  CHECK(*moved != inside);  // offset sa posunul
  CHECK_EQ(transcript.LineAt(*moved), line);  // riadok je ten isty

  // A ked sa blok pod znackou zbali tak, ze do neho uz nesiaha, znacka ostane
  // v nom -- pristat o blok dalej by bolo horsie nez pristat na zlom riadku.
  model::Mark deep;
  deep.set = true;
  deep.blockId = transcript.blocks()[2].id;
  deep.offset = 10000;
  const auto clamped = model::OffsetOf(transcript, deep);
  CHECK(clamped.has_value());
  CHECK_EQ(model::MarkAt(transcript, *clamped).blockId,
           transcript.blocks()[2].id);

  // Nenastaveny slot nema kam skocit.
  model::Bookmarks bookmarks;
  CHECK(!bookmarks.Get(5).set);
  CHECK(!model::OffsetOf(transcript, bookmarks.Get(5)).has_value());
  bookmarks.Set(5, mark);
  CHECK(bookmarks.Get(5).set);
  CHECK_EQ(bookmarks.Get(5).blockId, transcript.blocks()[2].id);
}

void TestBookmarkIntoCollapsedBlock() {
  TEST("bookmarks: znacka vo vnutri zbaleneho bloku ho rozbali (lkk.5.30)");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt");
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "riadok jeden\nriadok dva\nriadok tri"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK_EQ(transcript.blocks().size(), size_t{2});
  CHECK(transcript.blocks()[1].collapsed);
  std::string problem;

  // Rozbaleny blok, znacka na riadku "riadok dva", potom sa blok zbali.
  transcript.SetCollapsed(1, false);
  const std::wstring& text = transcript.Text();
  const size_t start = transcript.blocks()[1].start;
  const size_t two = text.find(L"riadok dva", start);
  const model::Mark deep = model::MarkAt(transcript, two);
  CHECK(!deep.collapsed);
  const model::Mark heading = model::MarkAt(transcript, start + 2);
  transcript.SetCollapsed(1, true);

  // Hlboka znacka chce blok rozbalit a po rozbaleni pristane na svojom riadku.
  const auto expand = model::BlockToExpand(transcript, deep);
  CHECK(expand.has_value());
  CHECK_EQ(*expand, size_t{1});
  // Bez rozbalenia nie je kam inam nez na zaciatok bloku.
  CHECK_EQ(*model::OffsetOf(transcript, deep), start);
  transcript.SetCollapsed(1, false);
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.LineAt(*model::OffsetOf(transcript, deep)),
           std::wstring(L"riadok dva"));
  CHECK(!model::BlockToExpand(transcript, deep).has_value());

  // Znacka na nadpise rozbaleneho bloku nic nerozbaluje: prvy riadok je
  // suhrn v oboch tvaroch.
  transcript.SetCollapsed(1, true);
  CHECK(!model::BlockToExpand(transcript, heading).has_value());
  CHECK_EQ(*model::OffsetOf(transcript, heading), start);

  // Znacka na zbalenom suhrne po rozbaleni pristane na nadpise, nie o kus
  // nizsie -- jej odstup bol merany v inom texte.
  const model::Mark onSummary = model::MarkAt(transcript, start + 5);
  CHECK(onSummary.collapsed);
  transcript.SetCollapsed(1, false);
  CHECK(!model::BlockToExpand(transcript, onSummary).has_value());
  CHECK_EQ(*model::OffsetOf(transcript, onSummary), start);
}

void TestBookmarksPersist() {
  TEST("bookmarks: zalozka prezije restart podla kotvy, nie podla poradia "
       "(lkk.7.12)");
  auto record = [](const char* uuid, const char* text) {
    proto::Json json = proto::Json::parse(R"({"type": "assistant",
        "message": {"content": [{"type": "text", "text": ""}]}})");
    json["uuid"] = uuid;
    json["message"]["content"][0]["text"] = text;
    return proto::TranslateRecord(json);
  };

  // Zivy beh: prompt (kotva az ozvenou), odpoved a druha odpoved.
  model::Transcript live;
  live.AppendUserPrompt(L"otazka");
  live.Append(record("a1", "prva odpoved\nriadok s nou"));
  live.Append(record("a2", "druha odpoved"));
  const size_t inside = live.Text().find(L"riadok s nou");
  model::Bookmarks marks;
  marks.Set(3, model::MarkAt(live, inside));
  marks.Set(4, model::MarkAt(live, live.blocks()[0].start));
  marks.Set(0, model::MarkAt(live, inside));
  // Prompt bez ozveny sa ulozit neda; slot 0 sa neuklada nikdy.
  CHECK(model::CanPersist(live, marks.Get(3)));
  CHECK(!model::CanPersist(live, marks.Get(4)));
  std::string saved = model::SerializeBookmarks(marks, live);
  // Jediny riadok, a je to slot 3.
  CHECK(saved.rfind("3 text ", 0) == 0);
  CHECK_EQ(saved.find('\n'), saved.size() - 1);
  // Ozvena pride po znacke: zapis si kotvu vypyta od bloku, nie zo znacky.
  live.Append({agent::PromptAnchored{"otazka", "u1"}});
  CHECK(model::CanPersist(live, marks.Get(4)));
  saved = model::SerializeBookmarks(marks, live);
  CHECK(saved.rfind("3 text ", 0) == 0);
  CHECK(saved.find("\n4 prompt 0 ") != std::string::npos);

  // Obnovena historia: iny blok navyse na zaciatku, ine Block::id, rovnake
  // kotvy.  Subor upraveny v Notepade ma \r\n a cudzie riadky.
  model::Transcript restored;
  restored.Append(record("a0", "starsi tah"));
  restored.AppendUserPrompt(L"otazka");
  restored.Append({agent::PromptAnchored{"otazka", "u1"}});
  restored.Append(record("a1", "prva odpoved\nriadok s nou"));
  std::string edited;
  for (const char c : saved) {
    if (c == '\n') edited += '\r';
    edited += c;
  }
  edited += "nezmysel\n5 text 1 0 0123 a1\n6 tool-use x 0 0123456789abcdef t\n"
            "0 text 0 0 0123456789abcdef a1\n7 nic 0 0 0123456789abcdef a1\n";
  model::Bookmarks read = model::ParseBookmarks(edited);
  for (size_t slot = 5; slot < model::Bookmarks::kSlots; ++slot) {
    CHECK(!read.Get(slot).set);
  }
  CHECK(!read.Get(0).set);
  model::Mark three = read.Get(3);
  CHECK(three.set);
  CHECK_EQ(three.blockId, model::kUnbound);
  // Pred Bind nema znacka kam skocit -- nikdy podla starych cisel blokov.
  CHECK(!model::OffsetOf(restored, three).has_value());
  CHECK(model::Bind(restored, three));
  CHECK_EQ(three.blockId, restored.blocks()[2].id);
  const auto back = model::OffsetOf(restored, three);
  CHECK(back.has_value());
  CHECK_EQ(restored.LineAt(*back), std::wstring(L"riadok s nou"));
  CHECK(!model::LineChanged(restored, three, *back));
  model::Mark four = read.Get(4);
  CHECK(model::Bind(restored, four));
  CHECK_EQ(four.blockId, restored.blocks()[1].id);
  // Precitana a nedohladana znacka sa zapise znova taka, aka prisla.
  CHECK_EQ(model::SerializeBookmarks(read, model::Transcript()), saved);

  // Blok s tou istou kotvou, ale inym textom: riadok nesedi a povie sa to.
  model::Transcript rewritten;
  rewritten.Append(record("a1", "prva odpoved\nuplne iny riadok"));
  model::Mark changed = read.Get(3);
  CHECK(model::Bind(rewritten, changed));
  const auto moved = model::OffsetOf(rewritten, changed);
  CHECK(moved.has_value());
  CHECK(model::LineChanged(rewritten, changed, *moved));

  // Kotva, ktoru nenesie ziadny blok (ina kotva, iny druh), sa nedohlada.
  model::Transcript other;
  other.Append(record("a9", "prva odpoved\nriadok s nou"));
  model::Mark lost = read.Get(3);
  CHECK(!model::Bind(other, lost));
  lost.kind = model::BlockKind::Thinking;
  CHECK(!model::Bind(restored, lost));
}

void TestFindSearchesCollapsedBlocks() {
  TEST("transcript: hladanie vidi aj do zbaleneho bloku a pretoci sa");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt");
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "riadok jeden\nIHLA v kope\nriadok tri"},
      {"type": "text", "text": "odpoved bez nej\na ihla na konci"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK_EQ(transcript.blocks().size(), size_t{3});
  CHECK(transcript.blocks()[1].collapsed);

  // Model nesmie tahat windows.h, takze test sklada velkost pismen sam.
  const model::Transcript::Fold fold = [](const std::wstring& text) {
    std::wstring folded = text;
    for (wchar_t& c : folded) c = static_cast<wchar_t>(std::towlower(c));
    return folded;
  };
  auto offsetOf = [&transcript](const model::SearchHit& hit) {
    return transcript.blocks()[hit.index].start + hit.offset;
  };

  // Vyskyt je za zbalenym riadkom: najde sa a po rozbaleni sedi offset.
  auto hit = transcript.Find(L"ihla", 0, false, fold);
  CHECK(hit.has_value());
  CHECK_EQ(hit->index, size_t{1});
  CHECK(!hit->wrapped);
  std::string problem;
  CHECK(!transcript.SetCollapsed(1, false).empty());
  CHECK(transcript.CheckInvariants(&problem));
  const size_t first = offsetOf(*hit);
  CHECK_EQ(transcript.LineAt(first), std::wstring(L"IHLA v kope"));

  // Dalej od nalezu, nie od zaciatku bloku.
  hit = transcript.Find(L"ihla", first, false, fold);
  CHECK(hit.has_value());
  CHECK_EQ(hit->index, size_t{2});
  CHECK(!hit->wrapped);
  const size_t second = offsetOf(*hit);
  CHECK_EQ(transcript.LineAt(second), std::wstring(L"a ihla na konci"));

  // Za poslednym sa pretoci a musi to povedat.
  hit = transcript.Find(L"ihla", second, false, fold);
  CHECK(hit.has_value());
  CHECK(hit->wrapped);
  CHECK_EQ(offsetOf(*hit), first);

  // Dozadu to iste zrkadlovo.
  hit = transcript.Find(L"ihla", second, true, fold);
  CHECK(hit.has_value());
  CHECK(!hit->wrapped);
  CHECK_EQ(offsetOf(*hit), first);
  hit = transcript.Find(L"ihla", first, true, fold);
  CHECK(hit.has_value());
  CHECK(hit->wrapped);
  CHECK_EQ(offsetOf(*hit), second);

  // Jediny vyskyt sa najde znova, s pretocenim -- inak by F3 znelo ako nic.
  CHECK(!transcript.SetCollapsed(1, true).empty());
  hit = transcript.Find(L"kope", transcript.blocks()[1].start, false, fold);
  CHECK(hit.has_value());
  CHECK_EQ(hit->index, size_t{1});
  hit = transcript.Find(L"konci", offsetOf(*transcript.Find(L"konci", 0, false,
                                                             fold)),
                        false, fold);
  CHECK(hit.has_value());
  CHECK(hit->wrapped);
  CHECK_EQ(hit->index, size_t{2});

  CHECK(!transcript.Find(L"seno", 0, false, fold).has_value());
  CHECK(!transcript.Find(L"", 0, false, fold).has_value());
}

void TestNextLinkSkipsFoldedText() {
  TEST("links: L ide len po viditelnych odkazoch, nepretoci sa (lkk.101)");
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prompt https://p.org");
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": "uvaha\npozri https://k.org/a"},
      {"type": "text", "text": "prva https://a.org a\ndruha https://b.org."}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK_EQ(transcript.blocks().size(), size_t{3});
  CHECK(transcript.blocks()[1].collapsed);
  const std::wstring& text = transcript.Text();
  auto url = [](const std::optional<model::Link>& link) {
    return link ? link->url : std::wstring(L"<ziadny>");
  };

  // Odkaz v zbalenom premyslani sa preskoci: prompt, potom rovno odpoved.
  const std::optional<model::Link> prompt = model::NextLink(text, 0);
  CHECK(url(prompt) == L"https://p.org");
  const std::optional<model::Link> first =
      model::NextLink(text, prompt->start);
  CHECK(url(first) == L"https://a.org");
  CHECK(transcript.blocks()[1].collapsed);
  // Bodka na konci vety nie je sucast; za poslednym nic, ziadne pretocenie.
  const std::optional<model::Link> second =
      model::NextLink(text, first->start);
  CHECK(url(second) == L"https://b.org");
  CHECK(!model::NextLink(text, second->start).has_value());

  // Dozadu: z prostriedku adresy na jej zaciatok, potom predosla, mimo
  // zbaleneho bloku; pred prvou nic.
  CHECK_EQ(model::PreviousLink(text, second->start + 5)->start,
           second->start);
  CHECK(url(model::PreviousLink(text, first->start)) == L"https://p.org");
  CHECK(!model::PreviousLink(text, prompt->start).has_value());

  // Rozbaleny blok uz svoj odkaz ponukne.
  CHECK(!transcript.SetCollapsed(1, false).empty());
  CHECK(url(model::NextLink(transcript.Text(), prompt->start)) ==
        L"https://k.org/a");

  CHECK(!model::NextLink(L"", 0).has_value());
  CHECK(!model::PreviousLink(L"", 0).has_value());
}

void TestLinksInText() {
  TEST("links: hranice adresy v texte (lkk.74)");
  auto only = [](const std::wstring& text) {
    const std::vector<model::Link> links = model::FindLinks(text);
    return links.size() == 1 ? links[0].url : std::wstring(L"<" +
           std::to_wstring(links.size()) + L">");
  };
  // Koniec vety a interpunkcia nie su sucast adresy, lomka na konci ano.
  CHECK(only(L"Pozri https://example.com.") == L"https://example.com");
  CHECK(only(L"https://example.com/a/, potom") == L"https://example.com/a/");
  CHECK(only(L"Naozaj http://x.org/?q=1!") == L"http://x.org/?q=1");
  // Zatvorky: markdown a veta zatvorku zatvoria, Wikipedia ju ma v paroch.
  CHECK(only(L"[docs](https://x.org/d)") == L"https://x.org/d");
  CHECK(only(L"(pozri https://x.org/d)") == L"https://x.org/d");
  CHECK(only(L"https://en.wikipedia.org/wiki/C_(jazyk).") ==
        L"https://en.wikipedia.org/wiki/C_(jazyk)");
  // Uvodzovky vsetkych druhov, backtick, lomene zatvorky, JSON.
  CHECK(only(L"`https://x.org/a`") == L"https://x.org/a");
  CHECK(only(L"<https://x.org/a>") == L"https://x.org/a");
  CHECK(only(L"{\"url\":\"https://x.org/a\"}") == L"https://x.org/a");
  CHECK(only(L"\x201Ehttps://x.org/a\x201C") == L"https://x.org/a");
  CHECK(only(L"**https://x.org/a**") == L"https://x.org/a");
  // Velke pismena v scheme, diakritika v ceste.
  CHECK(only(L"HTTPS://x.org/čaj") == L"HTTPS://x.org/čaj");
  // Nic za schemou, schema vnutri slova, ina schema.
  CHECK(model::FindLinks(L"https:// a http://").empty());
  CHECK(model::FindLinks(L"xhttps://x.org").empty());
  CHECK(model::FindLinks(L"file:///c:/x ftp://x.org").empty());

  const std::wstring text = L"a https://a.org b\nhttps://b.org https://a.org";
  const std::vector<model::Link> links = model::FindLinks(text);
  CHECK_EQ(links.size(), size_t{3});
  CHECK_EQ(links[0].start, size_t{2});
  CHECK_EQ(links[0].length, size_t{13});
  CHECK_EQ(links[1].start, size_t{18});

  // Kurzor na prvom znaku plati, za poslednym uz nie.
  CHECK(!model::LinkAt(text, 1).has_value());
  CHECK(model::LinkAt(text, 2)->url == L"https://a.org");
  CHECK(model::LinkAt(text, 14)->url == L"https://a.org");
  CHECK(!model::LinkAt(text, 15).has_value());
  CHECK(model::LinkAt(text, 20)->url == L"https://b.org");

  const std::vector<model::Link> distinct = model::DistinctLinks(text);
  CHECK_EQ(distinct.size(), size_t{2});
  CHECK(distinct[0].url == L"https://a.org");
  CHECK(distinct[1].url == L"https://b.org");

  // Nazov z markdownu; hola adresa ho nema; zatvorky v nazve sa paruju; nazov
  // neprejde cez zlom riadku.  Duplikat prevezme prvy nazov, ktory dostal.
  const std::vector<model::Link> titled = model::DistinctLinks(
      L"1. [PEP 744 – JIT (CPython)](https://peps.python.org/pep-0744/)\n"
      L"hola https://www.python.org/ a [Python](https://www.python.org/)\n"
      L"[zlom\n](https://x.org) [](https://y.org)");
  CHECK_EQ(titled.size(), size_t{4});
  CHECK(titled[0].title == L"PEP 744 – JIT (CPython)");
  CHECK(titled[0].url == L"https://peps.python.org/pep-0744/");
  CHECK(titled[1].url == L"https://www.python.org/");
  CHECK(titled[1].title == L"Python");
  CHECK(titled[2].title.empty());
  CHECK(titled[3].title.empty());
  CHECK(model::FindLinks(L"https://a.org")[0].title.empty());
}

void TestFileRefsInText() {
  TEST("file refs: cesty v texte a cislo riadku (lkk.7.10)");
  auto only = [](const std::wstring& text) {
    const std::vector<model::FileRef> refs = model::FindFileRefs(text);
    return refs.size() == 1 ? model::FileRefLabel(refs[0])
                            : std::wstring(L"<" + std::to_wstring(refs.size()) +
                                           L">");
  };
  // Relativna, absolutna, oba oddelovace, ./ a ../.
  CHECK(only(L"Uprav src/ui/x.cpp.") == L"src/ui/x.cpp");
  CHECK(only(L"pozri src\\ui\\x.cpp") == L"src\\ui\\x.cpp");
  CHECK(only(L"C:\\vcs\\a.txt") == L"C:\\vcs\\a.txt");
  CHECK(only(L"c:/vcs/a") == L"c:/vcs/a");
  CHECK(only(L"./run ../up/b") == L"<2>");
  // Riadok, riadok aj stlpec, dvojbodka za tym (ako gcc).
  CHECK(only(L"src/x.cpp:42") == L"src/x.cpp:42");
  CHECK(only(L"src/x.cpp:42:7: error") == L"src/x.cpp:42");
  CHECK(only(L"Makefile.am:3.") == L"Makefile.am:3");
  // Meno bez lomky len s priponou, ktora ma pismeno.
  CHECK(only(L"subor x.cpp a .gitignore") == L"<2>");
  CHECK(model::FindFileRefs(L"verzia 3.14 a ... alebo slovo").empty());
  // Markdown, zatvorky, backticky, JSON s dvojitymi spatnymi lomkami.
  CHECK(only(L"`src/x.cpp`") == L"src/x.cpp");
  CHECK(only(L"**src/x.cpp**") == L"src/x.cpp");
  CHECK(only(L"(pozri src/x.cpp)") == L"src/x.cpp");
  CHECK(only(L"{\"file_path\":\"C:\\\\vcs\\\\a.cpp\"}") == L"C:\\vcs\\a.cpp");
  CHECK(only(L"--file=src/x.cpp") == L"src/x.cpp");
  // Git Bash.
  CHECK(only(L"/c/vcs/a.cpp:9") == L"C:/vcs/a.cpp:9");
  // Dvojbodka mimo disku, adresy a ine schemy cesty nie su.
  CHECK(model::FindFileRefs(L"Note:x/y").empty());
  CHECK(model::FindFileRefs(L"https://x.org/src/a.cpp").empty());
  CHECK(model::FindFileRefs(L"file:///c:/x.txt ftp://h/a.txt").empty());

  // Kurzor: prvy znak plati, cislo riadku tiez, znak za koncom nie.
  const std::wstring text = L"a src/x.cpp:42 b";
  CHECK(!model::FileRefAt(text, 1).has_value());
  CHECK(model::FileRefAt(text, 2)->path == L"src/x.cpp");
  CHECK_EQ(model::FileRefAt(text, 13)->line, size_t{42});
  CHECK(!model::FileRefAt(text, 14).has_value());

  // Ta ista cesta s inym riadkom je iny ciel, s tym istym nie.
  const std::vector<model::FileRef> distinct =
      model::DistinctFileRefs(L"a.cpp:1 a.cpp:2 a.cpp:1 a.cpp");
  CHECK_EQ(distinct.size(), size_t{3});

  // Adresa a cesta na jednom riadku: kazda pod svojim kurzorom (Alt+Enter
  // skusa adresu prva, cesta ju nesmie prekryt).
  const std::wstring both = L"https://x.org/a.cpp src/b.cpp";
  CHECK(model::LinkAt(both, 3).has_value());
  CHECK(!model::FileRefAt(both, 3).has_value());
  CHECK(model::FileRefAt(both, 22)->path == L"src/b.cpp");
  CHECK(!model::LinkAt(both, 22).has_value());
}

void TestDecodeTextFile() {
  TEST("file refs: subor ako text a posun riadku (lkk.7.10)");
  std::wstring text;
  CHECK(model::DecodeTextFile("\xEF\xBB\xBF" "a\r\nb\rc\xC4\x8D", &text));
  CHECK(text == L"a\nb\nc\x010D");
  CHECK(model::DecodeTextFile(std::string("\xFF\xFE" "a\0\r\0\n\0", 8), &text));
  CHECK(text == L"a\n");
  CHECK(!model::DecodeTextFile(std::string("MZ\0\0", 4), &text));
  CHECK(model::DecodeTextFile("", &text));
  CHECK(text.empty());

  const std::wstring lines = L"prvy\ndruhy\ntreti";
  CHECK_EQ(model::LineOffset(lines, 0), size_t{0});
  CHECK_EQ(model::LineOffset(lines, 1), size_t{0});
  CHECK_EQ(model::LineOffset(lines, 2), size_t{5});
  CHECK_EQ(model::LineOffset(lines, 3), size_t{11});
  CHECK_EQ(model::LineOffset(lines, 99), size_t{11});
}

void TestCodeInText() {
  TEST("code: inline a ohradene bloky v markdowne (lkk.100)");
  auto codes = [](const std::wstring& text) {
    std::vector<std::wstring> found;
    for (const model::CodeSpan& span : model::FindCode(text)) {
      found.push_back(span.code);
    }
    return found;
  };
  using Codes = std::vector<std::wstring>;
  CHECK(codes(L"spusti `make check` a potom `ls`") ==
        (Codes{L"make check", L"ls"}));
  // Dlhsi beh backtickov zatvori len rovnako dlhy; medzera po stranach odide.
  CHECK(codes(L"``a ` b`` a `` `x` ``") == (Codes{L"a ` b", L"`x`"}));
  // Osamely backtick je pismeno a inline kod neprejde cez zlom riadku.
  CHECK(codes(L"it`s\nzle `ok`") == (Codes{L"ok"}));
  CHECK(codes(L"prazdne `` a ` `").empty());

  const std::wstring text =
      L"Uloz toto:\n  ```bash\n  echo `a`\n    odsadene\n  ```\nkoniec `x`";
  const std::vector<model::CodeSpan> spans = model::FindCode(text);
  CHECK_EQ(spans.size(), size_t{2});
  CHECK(spans[0].fenced);
  // Odsadenie plotu ide dole, hlbsie odsadenie zostane; backtick vnutri nie
  // je inline kod.
  CHECK(spans[0].code == L"echo `a`\n  odsadene");
  CHECK_EQ(spans[0].start, size_t{11});
  CHECK(text.substr(spans[0].start, spans[0].length) ==
        L"  ```bash\n  echo `a`\n    odsadene\n  ```");
  CHECK(!spans[1].fenced);
  CHECK(spans[1].code == L"x");

  // ```bash blok nezatvori, ~~~ aj dlhsi plot ano; neuzavrety plot nie je
  // kod a jeho riadok sa cita ako proza.
  CHECK(codes(L"```\na\n```bash\nb\n````") == (Codes{L"a\n```bash\nb"}));
  CHECK(codes(L"~~~\nc\n~~~") == (Codes{L"c"}));
  CHECK(codes(L"```py\nnedopisane `y`") == (Codes{L"y"}));
  CHECK(codes(L"```x``` a") == (Codes{L"x"}));
  CHECK(codes(L"```\n\n```").empty());

  // Kurzor na kode alebo tesne za nim, inak prvy za kurzorom, inak posledny.
  const std::wstring prose = L"a `b`\nspusti `c` alebo `d`\n\nkoniec";
  const std::vector<model::CodeSpan> all = model::FindCode(prose);
  auto at = [&](size_t offset) {
    const auto span = model::CodeAtOrAfter(all, offset);
    return span ? span->code : std::wstring(L"<nic>");
  };
  CHECK(at(0) == L"b");
  CHECK(at(2) == L"b");
  CHECK(at(5) == L"b");
  // Zaciatok riadku: `b` na konci predosleho je blizsie, ale ide sa dopredu.
  CHECK(at(6) == L"c");
  CHECK(at(16) == L"c");
  // Za `c`, blizsie k nemu nez k `d` -- a predsa `d`.
  CHECK(at(17) == L"d");
  CHECK(at(26) == L"d");
  // Za poslednym kodom uz nic nie je: posledny.
  CHECK(at(28) == L"d");
  CHECK(at(prose.size()) == L"d");
  CHECK(!model::CodeAtOrAfter({}, 3).has_value());
}

void TestCodeInTranscript() {
  TEST("code: offsety v prepise, meno hovoriaceho a zbalene bloky");
  model::Transcript transcript;
  transcript.SetAgentName(L"Claude");
  transcript.AppendUserPrompt(L"ako?");
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "text", "text": "```\nmake\n```\nalebo `ls`"},
      {"type": "tool_use", "id": "toolu_1", "name": "Bash",
       "input": {"command": "echo `x`"}}
    ]}
  })")));
  const std::vector<model::CodeSpan> spans = model::FindCode(transcript);
  // Plot stoji za menom hovoriaceho, a predsa je to plot.  Zbalene volanie
  // nastroja neponuka nic.
  CHECK_EQ(spans.size(), size_t{2});
  CHECK(spans[0].fenced);
  CHECK(spans[0].code == L"make");
  CHECK(transcript.Text().substr(spans[0].start, spans[0].length) ==
        L"```\nmake\n```");
  CHECK(transcript.Text().substr(spans[1].start, spans[1].length) == L"`ls`");
}

// Riadky: hlavicka 9..23, oddelovac 24..33, "| Ana | 30 |" 34..46,
// "| Bob |" 47..54, potom proza.
const wchar_t kTableText[] =
    L"Prehlad:\n| Meno | Vek |\n|---|:-:|\n| Ana | 30 |\n| Bob |\nkoniec";

void TestTablesInText() {
  TEST("tables: tabulky markdownu v texte (lkk.103)");
  const std::wstring text = kTableText;
  const std::vector<model::Table> tables = model::FindTables(text);
  CHECK_EQ(tables.size(), size_t{1});
  const model::Table& table = tables[0];
  CHECK_EQ(table.start, size_t{9});
  CHECK_EQ(table.end, size_t{54});
  // Oddelovac nie je riadok tabulky.
  CHECK_EQ(table.rows.size(), size_t{3});
  CHECK(table.rows[0].cells[0].text == L"Meno");
  CHECK_EQ(table.rows[0].cells[0].start, size_t{11});
  CHECK(table.rows[0].cells[1].text == L"Vek");
  CHECK(table.rows[1].cells[1].text == L"30");
  // Kratky riadok sa doplni prazdnou bunkou tam, kde riadok prestane hovorit.
  CHECK_EQ(table.rows[2].cells.size(), size_t{2});
  CHECK(table.rows[2].cells[1].text.empty());
  CHECK_EQ(table.rows[2].cells[1].start, size_t{54});

  auto at = [&](size_t offset) {
    const auto cell = model::CellAt(tables, offset);
    if (!cell) return std::wstring(L"<nic>");
    return std::to_wstring(cell->row) + L"," + std::to_wstring(cell->column);
  };
  CHECK(at(5) == L"<nic>");
  CHECK(at(9) == L"0,0");   // uvodna rura
  CHECK(at(16) == L"0,0");  // zatvaracia rura patri bunke
  CHECK(at(17) == L"0,1");
  CHECK(at(23) == L"0,1");  // koniec riadku
  CHECK(at(30) == L"0,1");  // oddelovac je hlavicka, stlpec podla pomlciek
  CHECK(at(36) == L"1,0");
  CHECK(at(54) == L"2,1");
  CHECK(at(56) == L"<nic>");

  auto shape = [](const std::wstring& source) {
    std::vector<std::vector<std::wstring>> rows;
    for (const model::Table& t : model::FindTables(source)) {
      for (const model::TableRow& row : t.rows) {
        std::vector<std::wstring> cells;
        for (const model::TableCell& cell : row.cells) {
          cells.push_back(cell.text);
        }
        rows.push_back(cells);
      }
    }
    return rows;
  };
  using Rows = std::vector<std::vector<std::wstring>>;
  // Rury na krajoch su volitelne.
  CHECK(shape(L"a | b\n--- | ---\n1 | 2") ==
        (Rows{{L"a", L"b"}, {L"1", L"2"}}));
  // Escapovana rura je text bunky.
  CHECK(shape(L"| x |\n|---|\n| a \\| b |") == (Rows{{L"x"}, {L"a | b"}}));
  // Dlhy riadok strati, co sa nezmesti.
  CHECK(shape(L"|a|b|\n|-|-|\n|1|2|3|") == (Rows{{L"a", L"b"}, {L"1", L"2"}}));
  // Tabulka konci riadkom bez rury.
  CHECK(shape(L"|a|\n|-|\n|1|\nproza\n|2|") == (Rows{{L"a"}, {L"1"}}));
  // V ohradenom bloku nie je tabulka nikdy.
  CHECK(shape(L"```\n| a | b |\n|---|---|\n```").empty());
  // Oddelovac s inym poctom buniek, alebo bez rury (to je ciara), nie je.
  CHECK(shape(L"| a | b |\n|---|\n").empty());
  CHECK(shape(L"a | b\n---").empty());
  CHECK(shape(L"| a |\n| b |").empty());
}

void TestTableJumps() {
  TEST("tables: T a Shift+T na dalsiu a predchadzajucu tabulku (lkk.105)");
  // Prva tabulka 0..10 (hlavicka 0..2, riadok "|1|" 8..10), proza 12..16,
  // druha tabulka od 18.
  const std::wstring text = L"|a|\n|-|\n|1|\nproza\n|b|\n|-|\n|2|";
  const std::vector<model::Table> tables = model::FindTables(text);
  CHECK_EQ(tables.size(), size_t{2});
  CHECK_EQ(tables[1].start, size_t{18});
  auto next = [&](size_t offset) {
    const auto t = model::NextTable(tables, offset);
    return t ? static_cast<int>(*t) : -1;
  };
  auto previous = [&](size_t offset) {
    const auto t = model::PreviousTable(tables, text, offset);
    return t ? static_cast<int>(*t) : -1;
  };
  // Z hlavicky prvej tabulky ide T na druhu, nie na tu istu.
  CHECK_EQ(next(0), 1);
  CHECK_EQ(next(9), 1);
  CHECK_EQ(next(18), -1);
  // Z riadku pod hlavickou ide Shift+T na hlavicku vlastnej tabulky,
  // z hlavicky na predchadzajucu, z prvej nikam.
  CHECK_EQ(previous(text.size()), 1);
  CHECK_EQ(previous(19), 0);
  CHECK_EQ(previous(14), 0);
  CHECK_EQ(previous(1), -1);
  CHECK_EQ(previous(0), -1);
  CHECK_EQ(model::NextTable({}, 0).has_value(), false);
}

void TestTableMoves() {
  TEST("tables: pohyb po bunkach ako v NVDA");
  const std::vector<model::Table> tables = model::FindTables(kTableText);
  using M = model::TableMove;
  auto move = [&](size_t row, size_t column, M how) {
    const auto to = model::MoveInTable(tables, {0, row, column}, how);
    if (!to) return std::wstring(L"okraj");
    return std::to_wstring(to->row) + L"," + std::to_wstring(to->column);
  };
  CHECK(move(0, 0, M::Right) == L"0,1");
  CHECK(move(0, 1, M::Right) == L"okraj");
  CHECK(move(0, 0, M::Left) == L"okraj");
  CHECK(move(0, 1, M::Down) == L"1,1");
  CHECK(move(2, 1, M::Down) == L"okraj");
  CHECK(move(0, 0, M::Up) == L"okraj");
  CHECK(move(1, 0, M::LastColumn) == L"1,1");
  CHECK(move(1, 1, M::FirstColumn) == L"1,0");
  CHECK(move(1, 1, M::LastRow) == L"2,1");
  CHECK(move(1, 0, M::FirstRow) == L"0,0");
  // Skok tam, kde kurzor uz je, je okraj, nie ta ista bunka znova.
  CHECK(move(0, 1, M::FirstRow) == L"okraj");
  CHECK(move(2, 1, M::LastColumn) == L"okraj");
  CHECK(!model::MoveInTable(tables, {5, 0, 0}, M::Right).has_value());
}

void TestTablesInTranscript() {
  TEST("tables: offsety v prepise a zbalene bloky");
  model::Transcript transcript;
  transcript.SetAgentName(L"Claude");
  transcript.AppendUserPrompt(L"ako?");
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "text", "text": "| a | b |\n|---|---|\n| 1 | 2 |"},
      {"type": "tool_use", "id": "toolu_1", "name": "Bash",
       "input": {"command": "echo '| x |'; echo '|---|'"}}
    ]}
  })")));
  const std::vector<model::Table> tables = model::FindTables(transcript);
  // Hlavicka stoji za menom hovoriaceho, a predsa je to tabulka.  Zbalene
  // volanie nastroja neponuka nic.
  CHECK_EQ(tables.size(), size_t{1});
  const std::wstring& text = transcript.Text();
  CHECK(text.substr(tables[0].rows[0].cells[1].start, 1) == L"b");
  CHECK(text.substr(tables[0].rows[1].cells[0].start, 1) == L"1");
  const auto cell = model::CellAt(tables, tables[0].rows[1].cells[1].start);
  CHECK(cell.has_value() && cell->row == 1 && cell->column == 1);
  // Kurzor pred menom hovoriaceho (tam ho da A) je na riadku hlavicky.
  const size_t line = text.rfind(L'\n', tables[0].rows[0].cells[0].start) + 1;
  CHECK(line < tables[0].rows[0].cells[0].area);
  const auto header = model::CellAt(tables, line);
  CHECK(header.has_value() && header->row == 0 && header->column == 0);
}

const wchar_t kListText[] =
    L"Kroky:\n- jedna\n  pokracovanie\n- dva\n  1. vnorena\n  2. druha\n\n"
    L"- tri\n\nkoniec\n* ina\n---\n- - -\n```\n- nie\n```";

void TestListsInText() {
  TEST("lists: zoznamy markdownu v texte (lkk.103)");
  const std::wstring text = kListText;
  const std::vector<model::List> lists = model::FindLists(text);
  // Vonkajsi, vnoreny za nim, a "* ina" po odstavci.  Ciara ani ohradeny
  // blok zoznam nie su.
  CHECK_EQ(lists.size(), size_t{3});
  if (lists.size() != 3) return;
  auto marker = [&](const wchar_t* what) { return text.find(what); };
  CHECK_EQ(lists[0].items.size(), size_t{3});
  CHECK_EQ(lists[0].start, marker(L"- jedna"));
  CHECK_EQ(lists[0].items[0].marker, marker(L"- jedna"));
  CHECK_EQ(lists[0].items[2].marker, marker(L"- tri"));
  // Koniec bez prazdnych riadkov za zoznamom.
  CHECK_EQ(lists[0].end, marker(L"- tri") + 5);
  CHECK_EQ(lists[1].items.size(), size_t{2});
  CHECK_EQ(lists[1].start, marker(L"  1. vnorena"));
  CHECK_EQ(lists[1].items[0].marker, marker(L"1. vnorena"));
  CHECK_EQ(lists[1].end, marker(L"druha") + 5);
  CHECK_EQ(lists[2].items.size(), size_t{1});
  CHECK_EQ(lists[2].end, marker(L"* ina") + 5);

  auto at = [&](size_t offset) {
    const auto list = model::ListAt(lists, offset);
    return list ? static_cast<int>(*list) : -1;
  };
  CHECK_EQ(at(marker(L"pokracovanie")), 0);
  CHECK_EQ(at(marker(L"vnorena")), 1);
  // Prazdny riadok pred "- tri" je este vonkajsi zoznam, vnoreny uz nie.
  CHECK_EQ(at(marker(L"druha") + 6), 0);
  CHECK_EQ(at(marker(L"koniec")), -1);
  CHECK_EQ(at(marker(L"Kroky")), -1);

  auto next = [&](size_t offset) {
    const auto item = model::NextItem(lists, offset);
    if (!item) return std::wstring(L"<nic>");
    return std::to_wstring(item->list) + L"," + std::to_wstring(item->item);
  };
  auto previous = [&](size_t offset) {
    const auto item = model::PreviousItem(lists, text, offset);
    if (!item) return std::wstring(L"<nic>");
    return std::to_wstring(item->list) + L"," + std::to_wstring(item->item);
  };
  CHECK(next(0) == L"0,0");
  CHECK(next(marker(L"- jedna")) == L"0,1");
  CHECK(next(marker(L"- dva")) == L"1,0");
  CHECK(next(marker(L"1. vnorena")) == L"1,1");
  CHECK(next(marker(L"2. druha")) == L"0,2");
  CHECK(next(marker(L"- tri")) == L"2,0");
  CHECK(next(marker(L"* ina")) == L"<nic>");
  CHECK(previous(marker(L"- tri")) == L"1,1");
  // Z pokracovania polozky sa ide na jej zaciatok.
  CHECK(previous(marker(L"pokracovanie") + 3) == L"0,0");
  CHECK(previous(marker(L"- jedna") + 2) == L"<nic>");

  // L a Shift+L (lkk.106): vnoreny zoznam je samostatny zoznam.
  auto nextList = [&](size_t offset) {
    const auto list = model::NextList(lists, offset);
    return list ? static_cast<int>(*list) : -1;
  };
  auto previousList = [&](size_t offset) {
    const auto list = model::PreviousList(lists, text, offset);
    return list ? static_cast<int>(*list) : -1;
  };
  CHECK_EQ(nextList(0), 0);
  CHECK_EQ(nextList(marker(L"- jedna")), 1);
  CHECK_EQ(nextList(marker(L"1. vnorena")), 2);
  CHECK_EQ(nextList(marker(L"* ina")), -1);
  // Z druhej polozky na zaciatok vlastneho zoznamu, z prvej na predosly.
  CHECK_EQ(previousList(marker(L"2. druha")), 1);
  CHECK_EQ(previousList(marker(L"1. vnorena")), 0);
  CHECK_EQ(previousList(marker(L"- tri")), 1);
  CHECK_EQ(previousList(marker(L"* ina")), 1);
  CHECK_EQ(previousList(marker(L"- jedna") + 2), -1);

  auto count =[](const std::wstring& source) {
    std::vector<size_t> items;
    for (const model::List& list : model::FindLists(source)) {
      items.push_back(list.items.size());
    }
    return items;
  };
  using Counts = std::vector<size_t>;
  // Ina odrazka alebo iny znak za cislom je novy zoznam.
  CHECK(count(L"- a\n* b") == (Counts{1, 1}));
  CHECK(count(L"1. a\n2) b") == (Counts{1, 1}));
  CHECK(count(L"1. a\n10. b\n+ c") == (Counts{2, 1}));
  // Cislo v proze, tucne pismo a ciara nie su polozky.
  CHECK(count(L"3.14 je pi\n**tucne**\n***\n1234567890. dlhe").empty());
  // Polozka bez textu je polozka; odsadeny ohradeny blok patri polozke.
  CHECK(count(L"-\n- b\n  ```\n  - nie\n  ```\n- c") == (Counts{3}));
  // Odstavec hned pod zoznamom ho konci.
  CHECK(count(L"- a\nodstavec\n- b") == (Counts{1, 1}));
}

void TestListsInTranscript() {
  TEST("lists: offsety v prepise a zbalene bloky");
  model::Transcript transcript;
  transcript.SetAgentName(L"Claude");
  transcript.AppendUserPrompt(L"co?");
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "text", "text": "- a\n- b"},
      {"type": "tool_use", "id": "toolu_1", "name": "Bash",
       "input": {"command": "printf '%s\\n' '- x' '- y'"}}
    ]}
  })")));
  const std::vector<model::List> lists = model::FindLists(transcript);
  // Zbalene volanie nastroja neponuka nic.
  CHECK_EQ(lists.size(), size_t{1});
  if (lists.empty()) return;
  const std::wstring& text = transcript.Text();
  CHECK(text.substr(lists[0].items[0].marker, 3) == L"- a");
  CHECK(text.substr(lists[0].items[1].marker, 3) == L"- b");
  // Prvy riadok zacina pred menom hovoriaceho, tam ho da A.
  const size_t line = text.rfind(L'\n', lists[0].items[0].marker) + 1;
  CHECK_EQ(lists[0].start, line);
  CHECK(line < lists[0].items[0].marker);
  CHECK(model::ListAt(lists, line).has_value());
  const auto first = model::NextItem(lists, 0);
  CHECK(first.has_value() && first->item == 0);
  const auto second = model::NextItem(lists, lists[0].items[0].marker);
  CHECK(second.has_value() && second->item == 1);
}

void TestHeadingsInText() {
  TEST("headings: ATX nadpisy, nie v kode (lkk.107)");
  const std::wstring text =
      L"# Jedna\n"
      L"text\n"
      L"## Dva\n"
      L"#bez medzery\n"
      L"    # odsadene je kod\n"
      L"```sh\n"
      L"# komentar\n"
      L"```\n"
      L"   ### Tri\n"
      L"####### sedem\n"
      L"##\n"
      L"koniec";
  const std::vector<model::Heading> headings = model::FindHeadings(text);
  auto at = [&text](const wchar_t* line) { return text.find(line); };
  CHECK_EQ(headings.size(), size_t{4});
  if (headings.size() != 4) return;
  CHECK_EQ(headings[0].line, size_t{0});
  CHECK_EQ(headings[0].level, size_t{1});
  CHECK_EQ(headings[1].line, at(L"## Dva"));
  CHECK_EQ(headings[1].level, size_t{2});
  CHECK_EQ(headings[2].line, at(L"   ### Tri"));
  CHECK_EQ(headings[2].level, size_t{3});
  // Prazdny nadpis je stale nadpis, ako v CommonMark.
  CHECK_EQ(headings[3].line, at(L"##\n"));

  auto next = [&](size_t offset, size_t level) {
    const auto h = model::NextHeading(headings, offset, level);
    return h ? static_cast<int>(*h) : -1;
  };
  auto previous = [&](size_t offset, size_t level) {
    const auto h = model::PreviousHeading(headings, text, offset, level);
    return h ? static_cast<int>(*h) : -1;
  };
  CHECK_EQ(next(0, 0), 1);
  CHECK_EQ(next(0, 3), 2);
  CHECK_EQ(next(0, 1), -1);
  CHECK_EQ(next(at(L"## Dva") + 4, 2), 3);
  // Kurzor kdekolvek na riadku nadpisu je na nom.
  CHECK_EQ(previous(at(L"## Dva") + 4, 0), 0);
  CHECK_EQ(previous(at(L"koniec"), 2), 3);
  CHECK_EQ(previous(at(L"koniec"), 1), 0);
  CHECK_EQ(previous(3, 0), -1);
}

void TestHeadingsInTranscript() {
  TEST("headings: znak nadpisu pred promptom a odpovedou (lkk.107)");
  auto build = [](model::Transcript& transcript, bool marks) {
    transcript.SetAgentName(L"claude");
    transcript.SetHeadingMarks(marks);
    transcript.AppendUserPrompt(L"co?");
    transcript.Append({agent::AssistantText{"## Uvod\ntext\n### Detail"}});
    agent::ToolCall call;
    call.id = "call_1";
    call.name = "Read";
    call.primary = "a.md";
    transcript.Append({agent::ToolCallStarted{call}});
    agent::ToolResult result;
    result.callId = "call_1";
    result.text = "# Skryty\ndruhy\ntreti";
    transcript.Append({agent::ToolCallFinished{result}});
  };
  model::Transcript marked;
  build(marked, true);
  std::vector<model::Heading> headings = model::FindHeadings(marked);
  const std::wstring& text = marked.Text();
  // Prompt, odpoved (jej "## " je na tom istom riadku), Detail; zbaleny
  // vystup nastroja nic.
  CHECK_EQ(headings.size(), size_t{3});
  if (headings.size() == 3) {
    CHECK_EQ(headings[0].line, size_t{0});
    CHECK_EQ(headings[0].level, size_t{1});
    CHECK(text.compare(headings[1].line, 12, L"# claude: ##") == 0);
    CHECK_EQ(headings[1].level, size_t{1});
    CHECK(text.compare(headings[2].line, 10, L"### Detail") == 0);
    CHECK_EQ(headings[2].level, size_t{3});
  }

  // Bez znaku su prompt a odpoved bez nadpisu; "## " na prvom riadku
  // odpovede ostava, ako tabulka a zoznam, od zaciatku riadku.
  model::Transcript plain;
  build(plain, false);
  headings = model::FindHeadings(plain);
  CHECK_EQ(headings.size(), size_t{2});
  if (headings.size() == 2) {
    CHECK(plain.Text().compare(headings[0].line, 10, L"claude: ##") == 0);
    CHECK_EQ(headings[0].level, size_t{2});
    CHECK_EQ(headings[1].level, size_t{3});
  }
}

void TestRateLimitParsing() {
  TEST("events: rate_limit_event");
  // Tvar NIE JE vymysleny a nie je ani odpozorovany: v korpuse ziadny
  // rate_limit_event nie je -- limit sa neda vyrobit na poziadanie. Polia su
  // odpisane zo schemy vo vnutri CLI (grep cez binarku, viz bd memory
  // 'ked-treba-zistit-ako-sa-claude-cli-sprava'): status je povinny, vsetko
  // ostatne volitelne. Preto sa tu testuje hlavne to, ze chybajuce pole nic
  // nerozbije.
  proto::Json full = proto::Json::parse(R"({
    "type": "rate_limit_event",
    "rate_limit_info": {
      "status": "allowed_warning",
      "rateLimitType": "five_hour",
      "utilization": 0.42,
      "resetsAt": 1700000000,
      "unifiedWindows": {
        "five_hour": {"utilization": 0.42, "resetsAt": 1700000000},
        "seven_day": {"utilization": 0.13, "resetsAt": 1700400000}
      }
    }
  })");
  proto::RateLimit limit;
  CHECK(proto::ParseRateLimit(full, &limit));
  CHECK_EQ(limit.status, std::string("allowed_warning"));
  CHECK_EQ(limit.limitType, std::string("five_hour"));
  CHECK_EQ(limit.resetsAt, 1700000000LL);
  CHECK(limit.fiveHourUtilization > 0.41 && limit.fiveHourUtilization < 0.43);
  CHECK(limit.sevenDayUtilization > 0.12 && limit.sevenDayUtilization < 0.14);

  // Holy zaznam: len status. Vsetko ostatne musi zostat na 'nepovedali'.
  proto::Json bare = proto::Json::parse(R"({
    "type": "rate_limit_event",
    "rate_limit_info": {"status": "rejected"}
  })");
  proto::RateLimit minimal;
  CHECK(proto::ParseRateLimit(bare, &minimal));
  CHECK_EQ(minimal.status, std::string("rejected"));
  CHECK(minimal.utilization < 0);
  CHECK(minimal.fiveHourUtilization < 0);
  CHECK_EQ(minimal.resetsAt, 0LL);

  // Iny typ zaznamu a zaznam bez info nie su chyba, len nie su rate limit.
  proto::RateLimit ignored;
  CHECK(!proto::ParseRateLimit(proto::Json::parse(R"({"type": "result"})"),
                               &ignored));
  CHECK(!proto::ParseRateLimit(
      proto::Json::parse(R"({"type": "rate_limit_event"})"), &ignored));
  CHECK(!proto::ParseRateLimit(
      proto::Json::parse(
          R"({"type": "rate_limit_event", "rate_limit_info": {}})"),
      &ignored));
}

void TestUsageResponseParsing() {
  TEST("control: get_usage dava limit bez promptu");
  // Tvar odmerany 2026-11-05 na CLI 2.1.314 (tools/probe_usage.notes.md),
  // skrateny na polia, ktore sa citaju. Pozor na rozdiel od rate_limit_event:
  // utilization je v PERCENTACH a resets_at je ISO 8601 retazec.
  proto::Json answer = proto::Json::parse(R"({
    "type": "control_response",
    "response": {
      "subtype": "success",
      "request_id": "usage-2",
      "response": {
        "subscription_type": "pro",
        "rate_limits_available": true,
        "rate_limits": {
          "five_hour": {"utilization": 26,
                        "resets_at": "2026-11-05T15:00:00.242538+00:00"},
          "seven_day": {"utilization": 100,
                        "resets_at": "2026-11-11T00:00:00.242560+00:00"},
          "seven_day_opus": null
        }
      }
    }
  })");
  CHECK_EQ(proto::MakeGetUsage("usage-2")["request"]["subtype"],
           proto::Json("get_usage"));
  agent::RateLimitChanged limit;
  CHECK(proto::ParseUsageResponse(answer, &limit));
  CHECK_EQ(limit.windows.size(), static_cast<size_t>(2));
  CHECK_EQ(limit.windows[0].minutes, 300);
  CHECK(limit.windows[0].used > 0.25 && limit.windows[0].used < 0.27);
  CHECK_EQ(limit.windows[0].resetsAt, 1793890800LL);
  CHECK_EQ(limit.windows[1].minutes, 7 * 24 * 60);
  CHECK_EQ(limit.windows[1].resetsAt, 1794355200LL);
  // Okno na 100 % je vycerpane; slovo pre varovanie CLI nikdy nepovedalo.
  CHECK(limit.state == agent::LimitState::Exhausted);

  // Ucet bez limitov planu (API kluc), chyba a cudzia odpoved nie su limit.
  agent::RateLimitChanged ignored;
  CHECK(!proto::ParseUsageResponse(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "success", "request_id": "usage-3",
                 "response": {"rate_limits_available": false,
                              "rate_limits": null}}
  })"), &ignored));
  CHECK(!proto::ParseUsageResponse(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "error", "request_id": "usage-4",
                 "error": "get_usage is not supported in this context"}
  })"), &ignored));
  answer["response"]["request_id"] = "init-1";
  CHECK(!proto::ParseUsageResponse(answer, &ignored));
}

void TestInitializeResponseParsing() {
  TEST("control: rezim povoleni sa vie uz z odpovede na initialize");
  // Odpozorovane cez tools/probe_init.py: CLI odpovie na 'initialize' este
  // pred prvym promptom a v odpovedi je 'current_permission_mode'. Model tam
  // NIE JE -- pole 'models' je katalog toho, co sa da poslat do --model,
  // a polozka "default" sa na ucte s "model": "opus" v settings.json rozvinie
  // na claude-sonnet-5. Citat model odtial by teda zobrazilo nespravny az do
  // prveho system/init.
  proto::Json record = proto::Json::parse(R"({
    "type": "control_response",
    "response": {
      "subtype": "success",
      "request_id": "init-1",
      "response": {
        "current_permission_mode": "acceptEdits",
        "pid": 9900,
        "session_state": "idle"
      }
    }
  })");
  proto::InitializeInfo info;
  CHECK(proto::ParseInitializeResponse(record, &info));
  CHECK_EQ(info.requestId, std::string("init-1"));
  CHECK_EQ(info.permissionMode, std::string("acceptEdits"));

  // Ucet je v tej istej odpovedi, teda sa vie tiez pred prvym tahom.
  // Odpozorovane cez tools/probe_dialog.py 2026-09-05. 'organization' sa
  // zamerne necita: na osobnom ucte je vyrobena z adresy ("<email>'s
  // Organization"), takze by to bol ten isty udaj druhy raz.
  proto::Json withAccount = proto::Json::parse(R"({
    "type": "control_response",
    "response": {
      "subtype": "success",
      "request_id": "init-2",
      "response": {
        "current_permission_mode": "default",
        "account": {
          "email": "niekto@example.com",
          "organization": "niekto@example.com's Organization",
          "subscriptionType": "Claude Pro",
          "apiProvider": "firstParty"
        }
      }
    }
  })");
  proto::InitializeInfo account;
  CHECK(proto::ParseInitializeResponse(withAccount, &account));
  CHECK_EQ(account.accountEmail, std::string("niekto@example.com"));
  CHECK_EQ(account.subscriptionType, std::string("Claude Pro"));
  CHECK_EQ(account.apiProvider, std::string("firstParty"));

  // Odpoved bez uctu je stale platna odpoved: rezim je to jedine, co o nej
  // rozhoduje. Keby chybajuci ucet parsovanie zhodil, prestal by sa vediet aj
  // rezim -- a ten sa vie vzdy.
  CHECK_EQ(info.accountEmail, std::string());
  CHECK_EQ(info.subscriptionType, std::string());

  // Zoznam slash prikazov je v tej istej odpovedi a je to JEDINY zdroj, ktory
  // nesie popis aj argumentHint -- 'slash_commands' v system/init su hole mena.
  // Tvar odmerany 2026-09-06 cez tools/probe_commands.py: 79 poloziek, z toho
  // 22 s neprazdnym argumentHint a 25 pluginovych s 'aliases'.
  proto::Json withCommands = proto::Json::parse(R"({
    "type": "control_response",
    "response": {
      "subtype": "success",
      "request_id": "init-3",
      "response": {
        "current_permission_mode": "default",
        "commands": [
          {"name": "code-review",
           "description": "Review the current diff.",
           "argumentHint": "[low|medium|high] [<pr#>]"},
          {"name": "mattpocock-skills:tdd",
           "description": "Test-driven development.",
           "argumentHint": "",
           "aliases": ["tdd"]},
          {"description": "Polozka bez mena sa zahadzuje"},
          "toto nie je objekt"
        ]
      }
    }
  })");
  proto::InitializeInfo withList;
  CHECK(proto::ParseInitializeResponse(withCommands, &withList));
  CHECK_EQ(withList.commands.size(), size_t{2});
  CHECK_EQ(withList.commands[0].name, std::string("code-review"));
  CHECK_EQ(withList.commands[0].argumentHint,
           std::string("[low|medium|high] [<pr#>]"));
  CHECK(withList.commands[0].aliases.empty());
  CHECK_EQ(withList.commands[1].aliases.size(), size_t{1});
  CHECK_EQ(withList.commands[1].aliases[0], std::string("tdd"));
  // Odpoved bez prikazov je stale platna odpoved, presne ako odpoved bez uctu.
  CHECK(info.commands.empty());
  CHECK(info.models.empty());

  // Katalog modelov pre F5: value je to, co ide do set_model. Tvar z
  // tools/probe_set_model.py (2.1.304, 2026-10-29).
  const proto::Json modelsAnswer = proto::Json::parse(R"json({
    "type": "control_response",
    "response": {
      "subtype": "success",
      "request_id": "init-4",
      "response": {
        "current_permission_mode": "default",
        "models": [
          {"value": "default", "resolvedModel": "claude-opus-5-5",
           "displayName": "Default (recommended)",
           "description": "Opus 5.5 for complex work",
           "supportsEffort": true,
           "supportedEffortLevels": ["low", "medium", "high", "xhigh", "max"]},
          {"value": "haiku", "resolvedModel": "claude-haiku-5-5"},
          {"displayName": "Bez value sa poslat neda"},
          7
        ]
      }
    }
  })json");
  proto::InitializeInfo withModels;
  CHECK(proto::ParseInitializeResponse(modelsAnswer, &withModels));
  CHECK_EQ(withModels.models.size(), size_t{2});
  CHECK_EQ(withModels.models[0].value, std::string("default"));
  CHECK_EQ(withModels.models[0].displayName,
           std::string("Default (recommended)"));
  CHECK_EQ(withModels.models[0].description,
           std::string("Opus 5.5 for complex work"));
  CHECK_EQ(withModels.models[1].value, std::string("haiku"));
  CHECK_EQ(withModels.models[1].displayName, std::string());
  // Stupne effortu v poradi CLI; model bez nich (haiku 4.5) ich nema vobec.
  CHECK_EQ(withModels.models[0].resolvedModel, std::string("claude-opus-5-5"));
  CHECK_EQ(withModels.models[0].supportedEffortLevels.size(), size_t{5});
  CHECK_EQ(withModels.models[0].supportedEffortLevels.front(),
           std::string("low"));
  CHECK_EQ(withModels.models[0].supportedEffortLevels.back(),
           std::string("max"));
  CHECK_EQ(withModels.models[1].resolvedModel, std::string("claude-haiku-5-5"));
  CHECK(withModels.models[1].supportedEffortLevels.empty());

  // Odpoved na nieco ine, chybova odpoved a zaznam bez modu nie su chyba, len
  // sa z nich rezim dozvediet neda.
  proto::InitializeInfo ignored;
  CHECK(!proto::ParseInitializeResponse(
      proto::Json::parse(R"({"type": "control_request"})"), &ignored));
  CHECK(!proto::ParseInitializeResponse(
      proto::Json::parse(
          R"({"type": "control_response",
              "response": {"subtype": "error", "request_id": "init-1"}})"),
      &ignored));
  CHECK(!proto::ParseInitializeResponse(
      proto::Json::parse(
          R"({"type": "control_response",
              "response": {"subtype": "success", "request_id": "init-1",
                           "response": {"pid": 1}}})"),
      &ignored));
}

// Cyklus Shift+Tab sa presunul z proto::NextPermissionMode do portu
// (agent::NextMode nad zoznamom rezimov adaptera).  Tu sa drzi proti tomu
// staremu pre kazdy rezim, aj neznamy -- prave tam sa dva cykly najlahsie
// rozidu a nikto by si to nevsimol.
void TestPortModeCycleMatchesClaude() {
  TEST("port: cyklus rezimov Claude je ten isty ako predtym");
  const agent::Capabilities claude = proto::ClaudeCapabilities();
  for (const char* mode : {"default", "acceptEdits", "plan", "auto",
                           "bypassPermissions", "dontAsk", "manual", "vymysleny"}) {
    CHECK_EQ(agent::NextMode(claude, mode), proto::NextPermissionMode(mode));
  }
  // Neznamy rezim (CLI este neodpovedalo) sa necykluje -- klavesa to povie.
  CHECK_EQ(agent::NextMode(claude, ""), std::string());
  // Bezny rezim sa v stavovom riadku nepise.
  const agent::Mode* ordinary = agent::FindMode(claude, "default");
  CHECK(ordinary != nullptr && ordinary->ordinary);
  const agent::Mode* plan = agent::FindMode(claude, "plan");
  CHECK(plan != nullptr && !plan->ordinary);
  // manual je ina meno pre default (CLI 2.1.288, tools/probe_cli_args.py):
  // zname, bezne, ale mimo cyklu, aby na nom Shift+Tab nikdy nepristal.
  const agent::Mode* manual = agent::FindMode(claude, "manual");
  CHECK(manual != nullptr && manual->ordinary && !manual->inCycle);
  CHECK(agent::FindMode(claude, "vymysleny") == nullptr);
  // Session hlasi plne id, katalog Claudu ma alias; najst sa musi oboma.
  // Model bez plneho id sa prazdnym retazcom nesmie trafit.
  std::vector<agent::ModelChoice> catalog(2);
  catalog[0].id = "opus";
  catalog[0].resolved = "claude-opus-5-5";
  catalog[1].id = "gpt-6-luna";
  CHECK(agent::FindModel(catalog, "opus") == &catalog[0]);
  CHECK(agent::FindModel(catalog, "claude-opus-5-5") == &catalog[0]);
  CHECK(agent::FindModel(catalog, "gpt-6-luna") == &catalog[1]);
  CHECK(agent::FindModel(catalog, "") == nullptr);
  CHECK(agent::FindModel(catalog, "vymysleny") == nullptr);
  // Stupen, ktory novy model nema, klesne na najblizsi nizsi, nie na predvoleny.
  const std::vector<std::string> wide = {"low", "medium", "high", "xhigh", "max"};
  const std::vector<std::string> narrow = {"low", "high"};
  const std::vector<std::string> top = {"max"};
  CHECK_EQ(agent::NearestEffort(wide, narrow, "high"), std::string("high"));
  CHECK_EQ(agent::NearestEffort(wide, narrow, "xhigh"), std::string("high"));
  CHECK_EQ(agent::NearestEffort(wide, narrow, "medium"), std::string("low"));
  CHECK_EQ(agent::NearestEffort(wide, top, "low"), std::string());
  CHECK_EQ(agent::NearestEffort(wide, {}, "high"), std::string());
  CHECK_EQ(agent::NearestEffort(wide, narrow, ""), std::string());
  CHECK_EQ(agent::NearestEffort(wide, narrow, "vymysleny"), std::string());
  // Agent bez rezimov nema kam cyklovat.
  CHECK_EQ(agent::NextMode(agent::Capabilities(), "default"), std::string());
}

// Dve sessions v tom istom priecinku mali rovnake meno v titulku, v menu Okno
// aj v tom, co NVDA povie pri Ctrl+Tab.  Cislo dostanu len tie, ktore ho
// potrebuju, a po zatvoreni sa precisluju bez dier.
void TestSessionOrdinals() {
  TEST("sessions: poradie v jednom priecinku");
  using W = std::vector<std::wstring>;
  using I = std::vector<int>;
  CHECK(app::SessionOrdinals(W{}) == I{});
  CHECK(app::SessionOrdinals(W{L"a"}) == I{0});
  CHECK(app::SessionOrdinals(W{L"a", L"b"}) == (I{0, 0}));
  CHECK(app::SessionOrdinals(W{L"a", L"b", L"a"}) == (I{1, 0, 2}));
  CHECK(app::SessionOrdinals(W{L"a", L"a", L"a"}) == (I{1, 2, 3}));
  // Druha z troch zatvorena: tretia je teraz druha.
  CHECK(app::SessionOrdinals(W{L"a", L"a"}) == (I{1, 2}));
  // Zostala jedna: cislo zmizne.
  CHECK(app::SessionOrdinals(W{L"b", L"a"}) == (I{0, 0}));
}

// Zoznam naposledy pouzitych priecinkov (claude-gui-lkk.89): jeden riadok na
// priecinok, pod agentom, ktory v nom robil naposledy, najnovsi prvy.
void TestMergeRecentFolders() {
  TEST("nedavne priecinky: zlucenie zo vsetkych agentov");
  CHECK(app::MergeRecentFolders({}).empty());

  const auto merged = app::MergeRecentFolders({
      {L"C:\\A", L"C:\\a", 100, 0},
      {L"C:\\B", L"C:\\b", 300, 0},
      // Ten isty priecinok od druheho agenta, novsi a inak napisany: vyhra
      // jeho pravopis aj agent.
      {L"C:\\A", L"c:/a", 200, 1},
      // Starsi zaznam priecinka B od druheho agenta nic nezmeni.
      {L"C:\\B", L"C:/B", 50, 1},
  });
  CHECK_EQ(merged.size(), size_t{2});
  CHECK(merged[0].path == L"C:\\b");
  CHECK_EQ(merged[0].lastActive, 300LL);
  CHECK_EQ(merged[0].backend, 0);
  CHECK(merged[1].path == L"c:/a");
  CHECK_EQ(merged[1].lastActive, 200LL);
  CHECK_EQ(merged[1].backend, 1);

  // Rovnaky cas: zostane prvy hlaseny, aj medzi priecinkami aj v ramci
  // jedneho, aby sa zoznam medzi dvoma otvoreniami dialogu nepreskladal.
  const auto ties = app::MergeRecentFolders({
      {L"X", L"x", 7, 0},
      {L"Y", L"y", 7, 0},
      {L"X", L"X", 7, 1},
  });
  CHECK_EQ(ties.size(), size_t{2});
  CHECK(ties[0].path == L"x");
  CHECK_EQ(ties[0].backend, 0);
  CHECK(ties[1].path == L"y");

  // Korene profilu (lkk.90): kluce uz normalizovane volajucim, prefix po
  // celych zlozkach, bez korenov vsetko.
  const std::vector<std::wstring> roots = {L"C:\\PRACA", L"D:"};
  CHECK(app::UnderAnyRoot(L"C:\\PRACA", roots));
  CHECK(app::UnderAnyRoot(L"C:\\PRACA\\X\\Y", roots));
  CHECK(!app::UnderAnyRoot(L"C:\\PRACAX", roots));
  CHECK(!app::UnderAnyRoot(L"C:\\INE", roots));
  CHECK(app::UnderAnyRoot(L"D:\\COKOLVEK", roots));
  CHECK(app::UnderAnyRoot(L"E:\\X", {}));
}

// Prikazovy riadok (invariant 16 a claude-gui-lkk.44.7).  Kazde z tychto
// pravidiel zlyhava ticho: volba, ktora sa stane priecinkom, alebo session,
// ktora sa spusti a mlci.
void TestArguments() {
  TEST("argumenty: oddelovac --, --backend a rezim proti backendu");
  using W = std::vector<std::wstring>;

  app::Arguments plain = app::Parse(W{L".", L"--model", L"haiku"});
  CHECK_EQ(plain.project, std::wstring(L"."));
  CHECK_EQ(plain.model, std::wstring(L"haiku"));
  CHECK(plain.error.empty());
  CHECK(plain.cliArgs.empty());

  // Neznama volba sa neprepošle a nestane sa z nej priecinok.
  app::Arguments unknown = app::Parse(W{L"--fork-session", L"."});
  CHECK(unknown.error.find(L"--fork-session") != std::wstring::npos);
  CHECK_EQ(unknown.project, std::wstring(L"."));

  // Volba s hodnotou na konci riadku nezje priecinok o slovo dalej.
  app::Arguments dangling = app::Parse(W{L"--model"});
  CHECK(!dangling.error.empty());
  CHECK(dangling.project.empty());
  app::Arguments danglingExe = app::Parse(W{L"--executable"});
  CHECK(!danglingExe.error.empty());
  app::Arguments exe = app::Parse(W{L"--executable", L"bin\\codex.exe", L"."});
  CHECK(exe.error.empty());
  CHECK_EQ(exe.executable, std::wstring(L"bin\\codex.exe"));
  CHECK_EQ(exe.project, std::wstring(L"."));

  // Za -- ide vsetko do CLI, aj to, co vyzera ako priecinok alebo nase volby.
  app::Arguments forwarded = app::Parse(
      W{L"C:\\p", L"--", L"--chrome", L"--add-dir", L"D:\\x", L"--help"});
  CHECK(forwarded.error.empty());
  CHECK(!forwarded.help);
  CHECK_EQ(forwarded.project, std::wstring(L"C:\\p"));
  CHECK_EQ(forwarded.cliArgs.size(), size_t{4});
  if (forwarded.cliArgs.size() == 4) {
    CHECK_EQ(forwarded.cliArgs[0], std::wstring(L"--chrome"));
    CHECK_EQ(forwarded.cliArgs[2], std::wstring(L"D:\\x"));
  }
  app::Arguments onlyCli = app::Parse(W{L"--", L"."});
  CHECK(onlyCli.project.empty());
  CHECK_EQ(onlyCli.cliArgs.size(), size_t{1});

  // --help vyhra aj nad preklepom pred nim; main ho obsluzi prvy.
  app::Arguments help = app::Parse(W{L"--bogus", L"--help"});
  CHECK(help.help);
  // --version rovnako: okno nevznikne a kontroly backendu mlcia.
  app::Arguments version = app::Parse(W{L".", L"--version", L"--bogus"});
  CHECK(version.version);
  CHECK(version.error.empty());
  app::Arguments versionBackend = app::Parse(W{L"--backend", L"x", L"--version"});
  app::CheckBackend(&versionBackend, {"claude"});
  CHECK(versionBackend.error.empty());

  // Profil (lkk.90): volba s hodnotou, bez nej sa odmietne a nestane sa
  // priecinkom.
  app::Arguments profiled =
      app::Parse(W{L"--settings", L"praca.txt", L"C:\\p"});
  CHECK_EQ(profiled.settings, std::wstring(L"praca.txt"));
  CHECK_EQ(profiled.project, std::wstring(L"C:\\p"));
  CHECK(profiled.error.empty());
  app::Arguments danglingSettings = app::Parse(W{L"--settings"});
  CHECK(danglingSettings.error.find(L"--settings") != std::wstring::npos);
  CHECK(danglingSettings.project.empty());
  // --check-updates je volba ako ktorakolvek ina: priecinok za nou zostane
  // priecinkom a start pokracuje.
  app::Arguments check = app::Parse(W{L"--check-updates", L"."});
  CHECK(check.checkUpdates);
  CHECK(check.error.empty());
  CHECK_EQ(check.project, std::wstring(L"."));

  // Hole --resume: na konci aj pred oddelovacom.
  app::Arguments bare = app::Parse(W{L".", L"--resume"});
  CHECK(bare.resume);
  CHECK(bare.resumeId.empty());
  app::Arguments bareBeforeCli = app::Parse(W{L".", L"--resume", L"--", L"-x"});
  CHECK(bareBeforeCli.resume);
  CHECK(bareBeforeCli.resumeId.empty());
  CHECK_EQ(bareBeforeCli.cliArgs.size(), size_t{1});
  app::Arguments both = app::Parse(W{L"-c", L"--resume", L"abc", L"."});
  CHECK(both.continueLatest);
  CHECK_EQ(both.resumeId, std::wstring(L"abc"));
  // Slovo s pomlckou za --resume je dalsia volba, nie id.
  app::Arguments bareBeforeOption = app::Parse(W{L"--resume", L"-c", L"."});
  CHECK(bareBeforeOption.resume);
  CHECK(bareBeforeOption.resumeId.empty());
  CHECK(bareBeforeOption.continueLatest);
  CHECK_EQ(bareBeforeOption.project, std::wstring(L"."));

  // --resume <priecinok>: priecinok je projekt a --resume je hole, ale len
  // ked ziadny iny priecinok na riadku nie je.
  auto isFolder = [](const std::wstring& word) {
    return word == L"." || word == L"C:\\proj";
  };
  app::Arguments folder = app::Parse(W{L"--resume", L"C:\\proj"});
  app::ResolveResume(&folder, isFolder);
  CHECK(folder.resume);
  CHECK(folder.resumeId.empty());
  CHECK_EQ(folder.project, std::wstring(L"C:\\proj"));
  app::Arguments dot = app::Parse(W{L"-r", L"."});
  app::ResolveResume(&dot, isFolder);
  CHECK(dot.resumeId.empty());
  CHECK_EQ(dot.project, std::wstring(L"."));
  app::Arguments id = app::Parse(W{L"--resume", L"abc"});
  app::ResolveResume(&id, isFolder);
  CHECK_EQ(id.resumeId, std::wstring(L"abc"));
  CHECK(id.project.empty());
  app::Arguments named = app::Parse(W{L"C:\\proj", L"--resume", L"."});
  app::ResolveResume(&named, isFolder);
  CHECK_EQ(named.resumeId, std::wstring(L"."));
  CHECK_EQ(named.project, std::wstring(L"C:\\proj"));

  // Backend: bez volby predvoleny, neznamy sa odmietne a vymenuju sa zname.
  const std::vector<std::string> known = {"claude"};
  app::Arguments defaulted = app::Parse(W{L"."});
  app::CheckBackend(&defaulted, known);
  CHECK_EQ(defaulted.backend, std::string("claude"));
  CHECK(defaulted.error.empty());
  app::Arguments wrong = app::Parse(W{L"--backend", L"gemini", L"."});
  app::CheckBackend(&wrong, known);
  CHECK(wrong.error.find(L"gemini") != std::wstring::npos);
  CHECK(wrong.error.find(L"claude") != std::wstring::npos);

  // Rezim sa overuje proti rezimom zvoleneho backendu a pri preklepe sa
  // vymenuju platne.
  const agent::Capabilities claude = proto::ClaudeCapabilities();
  app::Arguments plan = app::Parse(W{L"--permission-mode", L"plan", L"."});
  app::CheckMode(&plan, claude);
  CHECK(plan.error.empty());
  // Slovo, ktore CLI samo ponuka vo svojom --help, sa odmietnut nesmie.
  app::Arguments manual = app::Parse(W{L"--permission-mode", L"manual", L"."});
  app::CheckMode(&manual, claude);
  CHECK(manual.error.empty());
  app::Arguments typo = app::Parse(W{L"--permission-mode", L"plna", L"."});
  app::CheckMode(&typo, claude);
  CHECK(typo.error.find(L"plna") != std::wstring::npos);
  CHECK(typo.error.find(L"acceptEdits") != std::wstring::npos);
  // Prva chyba sa nepreplaca druhou.
  app::Arguments first = app::Parse(W{L"--bogus", L"--permission-mode", L"x"});
  app::CheckMode(&first, claude);
  CHECK(first.error.find(L"--bogus") != std::wstring::npos);

  // Napoveda hovori pravdu: kazdy rezim aj kazdy backend v nej je -- v kazdom
  // jazyku, lebo text je v katalogu a nie vedla Parse.
  for (const i18n::Lang lang : i18n::Languages()) {
    i18n::SetLanguage(lang);
    const std::wstring text = app::HelpText(
        L"2026.10.1", known, claude, L"C:\\nastavenia\\settings.txt");
    // Kde sa subor nastaveni hlada, nikto neuhadne; napoveda to musi povedat.
    CHECK(text.find(L"C:\\nastavenia\\settings.txt") != std::wstring::npos);
    CHECK(text.find(L"" APP_NAME L" 2026.10.1 ") == 0);
    for (const wchar_t* option :
         {L"--backend", L"--permission-mode", L"--model", L"--executable",
          L"--resume", L"--continue", L"--help", L"--version",
          L"--check-updates", L"--settings", L"language=", L".executable=",
          L".env.", L"projects=", L"F1"}) {
      CHECK(text.find(option) != std::wstring::npos);
    }
    for (const std::string& name : known) {
      CHECK(text.find(model::Utf16FromUtf8(name)) != std::wstring::npos);
    }
    for (const agent::Mode& mode : claude.modes) {
      CHECK(text.find(model::Utf16FromUtf8(mode.id)) != std::wstring::npos);
    }
    // Znacka bez argumentu by v texte zostala doslova.
    CHECK(text.find(L"{") == std::wstring::npos);
  }
  i18n::SetLanguage(i18n::Lang::kSlovak);
}

// Subor nastaveni (claude-gui-lkk.55).  Zly riadok sa odmieta, nie preskakuje:
// preskoceny preklep vyzera presne ako nastavenie, ktore nikto neurobil.
void TestSettings() {
  TEST("nastavenia: format, kontrola proti backendom a prednost");
  using W = std::vector<std::wstring>;
  std::map<std::string, agent::Capabilities> backends;
  backends["claude"] = proto::ClaudeCapabilities();
  backends["codex"] = proto::codex::CodexCapabilities();

  // BOM z Notepadu, CRLF, poznamky, medzery okolo = a prazdna hodnota.
  app::Settings good = app::Settings::Parse(
      "\xef\xbb\xbf# moje\r\n\r\nbackend = claude\r\n"
      "claude.permission-mode=auto\r\nclaude.model=\r\n"
      "codex.model=gpt-6-luna \xc4\x8d\r\n");
  good.Check(backends);
  CHECK(good.error().empty());
  CHECK_EQ(good.Get("backend"), std::string("claude"));
  CHECK_EQ(good.Get("claude.permission-mode"), std::string("auto"));
  CHECK_EQ(good.Get("claude.model"), std::string());
  CHECK_EQ(good.Get("codex.model"), std::string("gpt-6-luna \xc4\x8d"));
  CHECK_EQ(good.Get("chyba"), std::string());
  CHECK_EQ(good.entries().at("claude.permission-mode").line, 4);

  auto errorOf = [&backends](const char* text) {
    app::Settings settings = app::Settings::Parse(text);
    settings.Check(backends);
    return settings.error();
  };
  // Preklep v kluci, aj ked je hodnota prazdna.
  CHECK(errorOf("claude.permision-mode=auto\n").find(L"riadok 1") == 0);
  CHECK(!errorOf("claude.permision-mode=\n").empty());
  CHECK(!errorOf("gemini.model=x\n").empty());
  CHECK(!errorOf("permission-mode=auto\n").empty());
  CHECK(!errorOf("bez rovnasa\n").empty());
  CHECK(!errorOf("=hodnota\n").empty());
  // Rezim sa overuje proti backendu, ktoremu riadok patri -- aj ked bezi iny.
  const std::wstring mode = errorOf("backend=claude\ncodex.permission-mode=acceptEdits\n");
  CHECK(mode.find(L"riadok 2") == 0);
  CHECK(mode.find(L"acceptEdits") != std::wstring::npos);
  CHECK(errorOf("codex.permission-mode=plan\nclaude.permission-mode=plan\n").empty());
  CHECK(errorOf("backend=gemini\n").find(L"claude") != std::wstring::npos);
  // Dvakrat ten isty kluc: hlasi sa druhy riadok a meno prveho.
  const std::wstring twice = errorOf("claude.model=a\n# x\nclaude.model=b\n");
  CHECK(twice.find(L"riadok 3") == 0);
  CHECK(twice.find(L"riadku 1") != std::wstring::npos);
  // Prva chyba sa nepreplaca dalsou.
  CHECK(errorOf("x\ny\n").find(L"riadok 1") == 0);
  // CLI a prostredie (lkk.72): cesta sa neoveruje, meno premennej musi byt.
  CHECK(errorOf("codex.executable=Z:\\nie\\je.exe\nclaude.executable=\n"
                "codex.env.CODEX_HOME=E:\\c\nclaude.env.X=\n").empty());
  CHECK(!errorOf("codex.env.=x\n").empty());
  CHECK(!errorOf("codex.env=x\n").empty());
  CHECK(!errorOf("env.CODEX_HOME=x\n").empty());
  CHECK(!errorOf("gemini.executable=x\n").empty());
  // Windows neodlisi velkost pismen v mene premennej: druhy riadok je
  // ten isty kluc.  Iny backend nie.
  const std::wstring envTwice =
      errorOf("codex.env.CODEX_HOME=a\ncodex.env.codex_home=b\n");
  CHECK(envTwice.find(L"riadok 2") == 0);
  CHECK(envTwice.find(L"CODEX_HOME") != std::wstring::npos);
  CHECK(errorOf("codex.env.X=a\nclaude.env.x=b\n").empty());

  // Prednost: prikazovy riadok > subor > zabudovane.  Rezim a model sa beru
  // pre backend, ktory naozaj pobezi, nech ho povedal ktokolvek.
  const app::Settings file = app::Settings::Parse(
      "claude.permission-mode=auto\nclaude.model=opus\n"
      "codex.permission-mode=plan\n");
  app::Arguments none = app::Parse(W{L"."});
  app::ApplySettings(&none, file);
  CHECK(none.backend.empty());  // predvoleny dopise CheckBackend
  CHECK_EQ(none.permissionMode, std::wstring(L"auto"));
  CHECK_EQ(none.model, std::wstring(L"opus"));
  app::Arguments typed =
      app::Parse(W{L"--permission-mode", L"plan", L"--model", L"haiku", L"."});
  app::ApplySettings(&typed, file);
  CHECK_EQ(typed.permissionMode, std::wstring(L"plan"));
  CHECK_EQ(typed.model, std::wstring(L"haiku"));
  app::Arguments codex = app::Parse(W{L"--backend", L"codex", L"."});
  app::ApplySettings(&codex, file);
  CHECK_EQ(codex.permissionMode, std::wstring(L"plan"));
  CHECK(codex.model.empty());
  app::Arguments chosen = app::Parse(W{L"."});
  app::ApplySettings(&chosen,
                     app::Settings::Parse("backend=codex\ncodex.permission-mode=plan\n"));
  CHECK_EQ(chosen.backend, std::string("codex"));
  CHECK_EQ(chosen.permissionMode, std::wstring(L"plan"));
  // Rezim zo suboru prejde tou istou kontrolou ako napisany.
  app::CheckBackend(&chosen, {"claude", "codex"});
  app::CheckMode(&chosen, backends["codex"]);
  CHECK(chosen.error.empty());

  // Program zo suboru: relativna cesta voci priecinku appky, absolutna ako
  // je, napisana na riadku vyhra.  Prazdna premenna je sablona, nie "".
  const app::Settings programs = app::Settings::Parse(
      "codex.executable=bin\\codex-x.exe\ncodex.env.CODEX_HOME=E:\\c \xc4\x8d\n"
      "codex.env.EMPTY=\nclaude.executable=D:/cli/claude.exe\n"
      "claude.env.CLAUDE_CONFIG_DIR=F:\\c\n");
  const agent::Program codexProgram =
      app::ProgramFor(programs, "codex", L"", L"C:\\app");
  CHECK_EQ(codexProgram.path, std::wstring(L"C:\\app\\bin\\codex-x.exe"));
  CHECK_EQ(codexProgram.environment.size(), size_t{1});
  const std::wstring* home = codexProgram.Find(L"codex_home");
  CHECK(home != nullptr && *home == L"E:\\c \u010d");
  CHECK(codexProgram.Find(L"CLAUDE_CONFIG_DIR") == nullptr);
  CHECK_EQ(app::ProgramFor(programs, "claude", L"", L"C:\\app").path,
           std::wstring(L"D:/cli/claude.exe"));
  CHECK_EQ(app::ProgramFor(programs, "codex", L"C:\\typed.exe", L"C:\\app").path,
           std::wstring(L"C:\\typed.exe"));
  CHECK_EQ(app::ProgramFor(app::Settings::Parse("codex.executable=\\\\srv\\c.exe\n"),
                           "codex", L"", L"C:\\app").path,
           std::wstring(L"\\\\srv\\c.exe"));
  // Bez riadku: meno adaptera po PATH.
  CHECK(app::ProgramFor(app::Settings::Parse(""), "codex", L"", L"C:\\app")
            .path.empty());

  // Profil (lkk.90): prekryje globalny subor, prazdna hodnota v nom pusti
  // globalnu, zapis ide len do globalneho.
  app::Settings global = app::Settings::Parse(
      "backend=claude\nclaude.model=opus\ncodex.model=gpt\n"
      "codex.env.CODEX_HOME=G\ncodex.env.KEEP=k\n");
  const app::Settings profile = app::Settings::Parse(
      "backend=codex\ncodex.model=\nclaude.model=haiku\n"
      "codex.env.codex_home=P\nprojects=C:\\praca; ;D:/ine\n");
  global.Overlay(profile);
  CHECK_EQ(global.Get("backend"), std::string("codex"));
  CHECK_EQ(global.Get("claude.model"), std::string("haiku"));
  CHECK_EQ(global.Get("codex.model"), std::string("gpt"));
  app::Arguments layered = app::Parse(W{L"."});
  app::ApplySettings(&layered, global);
  CHECK_EQ(layered.backend, std::string("codex"));
  CHECK_EQ(layered.model, std::wstring(L"gpt"));
  // Ta ista premenna inou velkostou pismen: plati profil, nie obe.
  const agent::Program layeredProgram =
      app::ProgramFor(global, "codex", L"", L"C:\\app");
  CHECK_EQ(layeredProgram.environment.size(), size_t{2});
  const std::wstring* layeredHome = layeredProgram.Find(L"CODEX_HOME");
  CHECK(layeredHome != nullptr && *layeredHome == L"P");
  const std::vector<std::wstring> profileRoots = app::ProjectRoots(global);
  CHECK_EQ(profileRoots.size(), size_t{2});
  CHECK(profileRoots[0] == L"C:\\praca");
  CHECK(profileRoots[1] == L"D:/ine");
  CHECK(app::ProjectRoots(app::Settings::Parse("projects=\n")).empty());
  global.Set("last-update-check", "2026-11-04");
  CHECK(global.Serialize().find("praca") == std::string::npos);
  CHECK(global.Serialize().find("last-update-check=2026-11-04") !=
        std::string::npos);

  // Korene musia byt cele cesty; profil nesmie niest jazyk ani kluce, ktore
  // pise appka.
  CHECK(errorOf("projects=C:\\a;\\\\srv\\b\n").empty());
  CHECK(errorOf("projects=C:\\a;praca\n").find(L"praca") != std::wstring::npos);
  auto profileErrorOf = [&backends](const char* text) {
    app::Settings settings = app::Settings::Parse(text);
    settings.Check(backends);
    settings.CheckProfile();
    return settings.error();
  };
  CHECK(profileErrorOf("backend=codex\nprojects=C:\\a\n").empty());
  CHECK(profileErrorOf("sounds=0\nlanguage=en\n").find(L"riadok 2") == 0);
  CHECK(!profileErrorOf("last-update-check=2026-11-04\n").empty());
  CHECK(!profileErrorOf("skipped-version=2026.10.1\n").empty());
}

// Zapis do suboru nastaveni (invariant 22): co zapis nemeni, zostane bajt po
// bajte, lebo subor pise aj clovek.
void TestSettingsWrite() {
  TEST("nastavenia: zapis meni len svoj riadok");
  const std::string original =
      "\xef\xbb\xbf# moje poznamky\r\nclaude.permission-mode=auto\r\n\r\n"
      "last-update-check=2026-10-01\r\n";
  app::Settings same = app::Settings::Parse(original);
  CHECK_EQ(same.Serialize(), original);
  // Bez posledneho noveho riadku aj prazdny subor.
  CHECK_EQ(app::Settings::Parse("a=b").Serialize(), std::string("a=b"));
  CHECK_EQ(app::Settings::Parse("").Serialize(), std::string());

  app::Settings changed = app::Settings::Parse(original);
  changed.Set("last-update-check", "2026-10-05");
  changed.Set("skipped-version", "2026.10.2");
  CHECK_EQ(changed.Serialize(),
           std::string("\xef\xbb\xbf# moje poznamky\r\nclaude.permission-mode=auto\r\n"
                       "\r\nlast-update-check=2026-10-05\r\n"
                       "skipped-version=2026.10.2\r\n"));
  CHECK_EQ(changed.Get("skipped-version"), std::string("2026.10.2"));
  // Druhy zapis toho isteho kluca ide na jeho riadok, nie na koniec.
  changed.Set("skipped-version", "2026.10.3");
  const app::Settings reread = app::Settings::Parse(changed.Serialize());
  CHECK_EQ(reread.Get("skipped-version"), std::string("2026.10.3"));
  CHECK_EQ(reread.entries().size(), size_t{3});

  // Posledny riadok bez noveho riadku sa s pridanym nezlepi.
  app::Settings glued = app::Settings::Parse("a=b");
  glued.Set("c", "d");
  CHECK_EQ(glued.Serialize(), std::string("a=b\nc=d\n"));
  app::Settings fresh = app::Settings::Parse("");
  fresh.Set("check-updates", "0");
  CHECK_EQ(fresh.Serialize(), std::string("check-updates=0\n"));

  // Vypinac: zapnuty, kym subor vyslovne nepovie 0.
  CHECK(app::Settings::Parse("").CheckUpdates());
  CHECK(app::Settings::Parse("check-updates=1\n").CheckUpdates());
  CHECK(!app::Settings::Parse("check-updates=0\n").CheckUpdates());
  std::map<std::string, agent::Capabilities> backends;
  backends["claude"] = proto::ClaudeCapabilities();
  app::Settings updates = app::Settings::Parse(
      "check-updates=1\nlast-update-check=hocico\nskipped-version=\n");
  updates.Check(backends);
  CHECK(updates.error().empty());
  app::Settings yes = app::Settings::Parse("check-updates=ano\n");
  yes.Check(backends);
  CHECK(yes.error().find(L"ano") != std::wstring::npos);
  // Zvuky (claude-gui-lkk.75): ten isty vypinac.
  CHECK(app::Settings::Parse("").Sounds());
  CHECK(!app::Settings::Parse("sounds=0\n").Sounds());
  app::Settings sounds = app::Settings::Parse("sounds=1\n");
  sounds.Check(backends);
  CHECK(sounds.error().empty());
  app::Settings soundsOff = app::Settings::Parse("sounds=off\n");
  soundsOff.Check(backends);
  CHECK(soundsOff.error().find(L"sounds") != std::wstring::npos);
  // Nadpisy markdownu: predvolene zapnute, ten isty vypinac.
  CHECK(app::Settings::Parse("").HeadingMarks());
  CHECK(!app::Settings::Parse("heading-marks=0\n").HeadingMarks());
  app::Settings marksOff = app::Settings::Parse("heading-marks=nie\n");
  marksOff.Check(backends);
  CHECK(marksOff.error().find(L"heading-marks") != std::wstring::npos);
  // Potvrdenie prerusenia: predvolene zapnute, ten isty vypinac.
  CHECK(app::Settings::Parse("").ConfirmInterrupt());
  CHECK(!app::Settings::Parse("confirm-interrupt=0\n").ConfirmInterrupt());
  app::Settings confirmBad = app::Settings::Parse("confirm-interrupt=ano\n");
  confirmBad.Check(backends);
  CHECK(confirmBad.error().find(L"confirm-interrupt") != std::wstring::npos);
  CHECK(soundsOff.error().find(L"off") != std::wstring::npos);

  // Jazyk: sk, en alebo prazdny riadok-sablona; nic ine.
  app::Settings language = app::Settings::Parse("language=en\n");
  language.Check(backends);
  CHECK(language.error().empty());
  CHECK_EQ(language.Get(app::kLanguageKey), std::string("en"));
  app::Settings template_ = app::Settings::Parse("language=\n");
  template_.Check(backends);
  CHECK(template_.error().empty());
  app::Settings german = app::Settings::Parse("language=de\n");
  german.Check(backends);
  CHECK(german.error().find(L"de") != std::wstring::npos);
}

// Ako win::FolderKey, bez windows.h: lomky, koncova lomka, velkost pismen.
std::wstring TestFolderKey(std::wstring path) {
  for (wchar_t& c : path) {
    if (c == L'/') c = L'\\';
    if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
  }
  while (!path.empty() && path.back() == L'\\') path.pop_back();
  return path;
}

// Nastavenia podla projektu (claude-gui-lkk.56): sekcia [cesta] nesie rezim
// a model, uzsie pravidlo vyhra.
void TestSettingsProjects() {
  TEST("nastavenia: sekcie podla projektu");
  using W = std::vector<std::wstring>;
  std::map<std::string, agent::Capabilities> backends;
  backends["claude"] = proto::ClaudeCapabilities();
  backends["codex"] = proto::codex::CodexCapabilities();
  auto errorOf = [&backends](const char* text) {
    app::Settings settings = app::Settings::Parse(text);
    settings.Check(backends, TestFolderKey);
    return settings.error();
  };

  // Sekcia plati len pre svoj priecinok, napisany hocijako.
  app::Settings main = app::Settings::Parse(
      "claude.permission-mode=auto\nclaude.model=opus\n\n"
      "[C:\\vcs\\x]\nclaude.permission-mode=plan\nclaude.model=\n\n"
      "[ D:/ine ]\ncodex.model=gpt\n");
  main.Check(backends, TestFolderKey);
  CHECK(main.error().empty());
  CHECK_EQ(main.entries().size(), size_t{2});
  const app::Settings x = main.ForProject(L"c:/VCS/x/", TestFolderKey);
  CHECK_EQ(x.Get("claude.permission-mode"), std::string("plan"));
  // Prazdna hodnota v sekcii je sablona, pusti globalnu.
  CHECK_EQ(x.Get("claude.model"), std::string("opus"));
  CHECK_EQ(main.ForProject(L"D:\\ine", TestFolderKey).Get("codex.model"),
           std::string("gpt"));
  CHECK_EQ(main.ForProject(L"C:\\vcs\\xy", TestFolderKey)
               .Get("claude.permission-mode"),
           std::string("auto"));
  CHECK_EQ(main.ForProject(L"", TestFolderKey).Get("claude.permission-mode"),
           std::string("auto"));
  CHECK(main.Get("codex.model").empty());
  // Druhy vyber nenecha prvy.
  CHECK_EQ(x.ForProject(L"D:\\ine", TestFolderKey).Get("claude.permission-mode"),
           std::string("auto"));
  app::Arguments typed = app::Parse(W{L"--permission-mode", L"default", L"."});
  app::ApplySettings(&typed, x);
  CHECK_EQ(typed.permissionMode, std::wstring(L"default"));
  app::Arguments none = app::Parse(W{L"."});
  app::ApplySettings(&none, x);
  CHECK_EQ(none.permissionMode, std::wstring(L"plan"));

  // Prednost: sekcia profilu > sekcia hlavneho > profil > hlavny.
  app::Settings layered = app::Settings::Parse(
      "claude.model=main\n[C:\\p]\nclaude.model=main-p\n"
      "claude.permission-mode=plan\n");
  layered.Overlay(app::Settings::Parse(
      "claude.model=profile\nclaude.permission-mode=auto\n"
      "[c:\\P\\]\nclaude.model=profile-p\n"));
  const app::Settings p = layered.ForProject(L"C:\\p", TestFolderKey);
  CHECK_EQ(p.Get("claude.model"), std::string("profile-p"));
  CHECK_EQ(p.Get("claude.permission-mode"), std::string("plan"));
  CHECK_EQ(layered.ForProject(L"C:\\q", TestFolderKey).Get("claude.model"),
           std::string("profile"));

  // V sekcii len rezim a model, rezim podla backendu, cela cesta, priecinok
  // raz, kluc raz.
  CHECK(errorOf("[C:\\a]\ncodex.permission-mode=plan\nclaude.model=x\n").empty());
  const std::wstring backend = errorOf("[C:\\a]\nbackend=codex\n");
  CHECK(backend.find(L"riadok 2") == 0);
  CHECK(backend.find(L"backend") != std::wstring::npos);
  CHECK(!errorOf("[C:\\a]\ncodex.executable=c.exe\n").empty());
  CHECK(!errorOf("[C:\\a]\ncodex.env.CODEX_HOME=E:\\c\n").empty());
  CHECK(!errorOf("[C:\\a]\nsounds=0\n").empty());
  CHECK(!errorOf("[C:\\a]\ngemini.model=x\n").empty());
  CHECK(errorOf("[C:\\a]\ncodex.permission-mode=acceptEdits\n")
            .find(L"acceptEdits") != std::wstring::npos);
  CHECK(errorOf("[praca]\n").find(L"riadok 1") == 0);
  CHECK(!errorOf("[]\n").empty());
  const std::wstring twice = errorOf("[C:\\a]\n\n[c:/A/]\n");
  CHECK(twice.find(L"riadok 3") == 0);
  CHECK(twice.find(L"riadku 1") != std::wstring::npos);
  CHECK(!errorOf("[C:\\a]\nclaude.model=a\nclaude.model=b\n").empty());
  // Ten isty kluc hore aj v sekcii nie je duplicita.
  CHECK(errorOf("claude.model=a\n[C:\\a]\nclaude.model=b\n").empty());
  // Neuzavreta zatvorka nie je sekcia.
  CHECK(!errorOf("[C:\\a\n").empty());

  // Zapis: novy kluc pred prvu sekciu, nie do poslednej.
  app::Settings written = app::Settings::Parse(
      "claude.model=a\r\n\r\n[C:\\a]\r\nclaude.model=b\r\n");
  written.Set("last-update-check", "2026-11-09");
  CHECK_EQ(written.Serialize(),
           std::string("claude.model=a\r\nlast-update-check=2026-11-09\r\n\r\n"
                       "[C:\\a]\r\nclaude.model=b\r\n"));
  // A dalsi zapis trafi svoj riadok aj po posune.
  written.Set("last-update-check", "2026-11-10");
  written.Set("skipped-version", "2026.11.1");
  const app::Settings reread = app::Settings::Parse(written.Serialize());
  CHECK_EQ(reread.Get("last-update-check"), std::string("2026-11-10"));
  CHECK_EQ(reread.Get("skipped-version"), std::string("2026.11.1"));
  CHECK_EQ(reread.entries().size(), size_t{3});
  CHECK_EQ(reread.ForProject(L"C:\\a", TestFolderKey).Get("claude.model"),
           std::string("b"));
  app::Settings onlySection = app::Settings::Parse("[C:\\a]\nclaude.model=b\n");
  onlySection.Set("sounds", "0");
  CHECK_EQ(onlySection.Serialize(),
           std::string("sounds=0\n[C:\\a]\nclaude.model=b\n"));
}

// Zvukovy signal ako WAV v pamati (claude-gui-lkk.75).  PlaySoundW zly
// subor odmietne ticho -- signal, ktory nezaznie, sa nikde neohlasi.
void TestToneWave() {
  gCurrentTest = "TestToneWave";
  auto u32 = [](const std::vector<std::uint8_t>& w, size_t at) {
    return static_cast<std::uint32_t>(w[at]) | (w[at + 1] << 8) |
           (w[at + 2] << 16) | (static_cast<std::uint32_t>(w[at + 3]) << 24);
  };
  auto sample = [](const std::vector<std::uint8_t>& w, size_t index) {
    const size_t at = 44 + index * 2;
    return static_cast<std::int16_t>(w[at] | (w[at + 1] << 8));
  };

  // 100 ms tonu + 50 ms pauzy + 40 ms tonu.
  const std::vector<std::uint8_t> wave =
      tone::MakeWave({{440, 100}, {0, 50}, {880, 40}}, 0.5);
  const size_t frames = static_cast<size_t>(tone::kSampleRate) * 190 / 1000;
  CHECK_EQ(wave.size(), 44 + frames * 2);
  CHECK_EQ(std::string(wave.begin(), wave.begin() + 4), std::string("RIFF"));
  CHECK_EQ(u32(wave, 4), static_cast<std::uint32_t>(wave.size() - 8));
  CHECK_EQ(std::string(wave.begin() + 8, wave.begin() + 16),
           std::string("WAVEfmt "));
  CHECK_EQ(u32(wave, 24), static_cast<std::uint32_t>(tone::kSampleRate));
  CHECK_EQ(std::string(wave.begin() + 36, wave.begin() + 40),
           std::string("data"));
  CHECK_EQ(u32(wave, 40), static_cast<std::uint32_t>(frames * 2));

  // Nabeh a dobeh: kazdy ton zacina a konci v nule, inak cvakne.
  const size_t first = static_cast<size_t>(tone::kSampleRate) * 100 / 1000;
  CHECK_EQ(sample(wave, 0), 0);
  CHECK(std::abs(sample(wave, first - 1)) < 200);
  CHECK(std::abs(sample(wave, frames - 1)) < 200);

  // Pauza je ticho a amplituda drzi strop.
  const size_t rest = first + tone::kSampleRate * 50 / 1000;
  int loudest = 0;
  for (size_t i = first; i < rest; ++i) CHECK_EQ(sample(wave, i), 0);
  for (size_t i = 0; i < frames; ++i) {
    loudest = std::max(loudest, std::abs(static_cast<int>(sample(wave, i))));
  }
  CHECK(loudest <= 16384);
  CHECK(loudest > 16000);

  // Klik: plny hned na zaciatku, potom slabne a konci v nule.  Doznievanie
  // je cele zmysel -- ton by sa pomylil so signalom konca tahu.
  const std::vector<std::uint8_t> click = tone::MakeClick(1500, 30, 40.0, 0.5);
  const size_t clickFrames = static_cast<size_t>(tone::kSampleRate) * 30 / 1000;
  CHECK_EQ(click.size(), 44 + clickFrames * 2);
  CHECK_EQ(u32(click, 40), static_cast<std::uint32_t>(clickFrames * 2));
  auto peakOf = [&](size_t from, size_t to) {
    int peak = 0;
    for (size_t i = from; i < to; ++i) {
      peak = std::max(peak, std::abs(static_cast<int>(sample(click, i))));
    }
    return peak;
  };
  const size_t third = clickFrames / 3;
  CHECK(peakOf(0, third) > 15000);
  CHECK(peakOf(0, third) <= 16384);
  CHECK(peakOf(third, 2 * third) < peakOf(0, third));
  CHECK_EQ(sample(click, clickFrames - 1), 0);
}

// Pravidla aktualizacii bez siete (claude-gui-lkk.53).
void TestUpdateRules() {
  TEST("aktualizacie: verzia, znacka, sucet, ponuka, plan vymeny");
  using version::Number;
  // Ako cisla, nie ako text.
  CHECK(*version::Parse(L"2026.9.5") < *version::Parse(L"2026.10.1"));
  CHECK(version::Parse(L"v2026.10.1") == (Number{2026, 10, 1}));
  CHECK(!version::Parse(L"2026.10.1-5-gabc1234"));
  CHECK(!version::Parse(L"2026.10.1-dirty"));
  CHECK(!version::Parse(L"0.0.0-6ce7657"));
  CHECK(!version::Parse(L"2026.10"));
  CHECK(!version::Parse(L"2026.10.123456"));
  CHECK(!version::Parse(L""));

  CHECK(update::TagFromLocation(
            L"https://github.com/lpintes/agentaloud/releases/tag/v2026.10.2") ==
        std::optional<std::wstring>(L"v2026.10.2"));
  CHECK(!update::TagFromLocation(L"https://github.com/lpintes/agentaloud/releases"));
  CHECK(!update::TagFromLocation(L"https://github.com/x/releases/tag/nightly"));

  const std::string sums =
      "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef  AgentAloud.zip\r\n"
      "1111111111111111111111111111111111111111111111111111111111111111 *SHA.txt\n";
  CHECK(update::HashFor(sums, "AgentAloud.zip") ==
        std::optional<std::string>(
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  CHECK(update::HashFor(sums, "SHA.txt").has_value());
  CHECK(!update::HashFor(sums, "AgentAloud-2026.10.1.zip"));

  const Number current{2026, 10, 1};
  CHECK(update::ShouldOffer(current, L"v2026.10.2", L""));
  CHECK(!update::ShouldOffer(current, L"v2026.10.1", L""));
  CHECK(!update::ShouldOffer(current, L"v2026.9.9", L""));
  CHECK(!update::ShouldOffer(std::nullopt, L"v2026.10.2", L""));  // vyvojove
  CHECK(!update::ShouldOffer(current, L"v2026.10.2", L"2026.10.2"));
  CHECK(update::ShouldOffer(current, L"v2026.10.3", L"2026.10.2"));
  // Rucna kontrola odpoveda vzdy, a preskocenu verziu ponukne znova.
  using update::AskedAnswer;
  CHECK(update::AnswerAsked(current, L"v2026.10.2") == AskedAnswer::kOffer);
  CHECK(update::AnswerAsked(current, L"v2026.10.1") == AskedAnswer::kNewest);
  CHECK(update::AnswerAsked(current, L"v2026.9.9") == AskedAnswer::kNewest);
  CHECK(update::AnswerAsked(std::nullopt, L"v2026.10.2") ==
        AskedAnswer::kDevelopment);
  CHECK(update::AnswerAsked(current, L"nightly") == AskedAnswer::kUnreadable);
  CHECK(update::CheckDue(L"2026-10-04", L"2026-10-05"));
  CHECK(update::CheckDue(L"", L"2026-10-05"));
  CHECK(!update::CheckDue(L"2026-10-05", L"2026-10-05"));

  // Plan: vrchny priecinok sa zreze, config/ sa vynecha.
  using W = std::vector<std::wstring>;
  const update::Plan plan = update::PlanReplace(
      W{L"AgentAloud-2026.10.2/agentaloud.exe",
        L"AgentAloud-2026.10.2\\nvdaControllerClient.dll",
        L"AgentAloud-2026.10.2/Config/settings.txt",
        L"AgentAloud-2026.10.2/prism/a.dll"},
      L"agentaloud.exe");
  CHECK(plan.error.empty());
  CHECK_EQ(plan.files.size(), size_t{3});
  if (plan.files.size() == 3) {
    CHECK_EQ(plan.files[0].to, std::wstring(L"agentaloud.exe"));
    CHECK_EQ(plan.files[1].to, std::wstring(L"nvdaControllerClient.dll"));
    CHECK_EQ(plan.files[2].to, std::wstring(L"prism\\a.dll"));
    CHECK_EQ(plan.files[2].from, std::wstring(L"AgentAloud-2026.10.2/prism/a.dll"));
  }
  // Bez vrchneho priecinka sa nic nezreze.
  const update::Plan flat =
      update::PlanReplace(W{L"agentaloud.exe", L"x/y.dll"}, L"agentaloud.exe");
  CHECK(flat.error.empty());
  CHECK_EQ(flat.files.size(), size_t{2});
  // Cesta mimo priecinka appky odmietne cely balik.
  CHECK(!update::PlanReplace(W{L"agentaloud.exe", L"../x.dll"}, L"agentaloud.exe")
             .error.empty());
  CHECK(!update::PlanReplace(W{L"agentaloud.exe", L"C:\\x.dll"}, L"agentaloud.exe")
             .error.empty());
  CHECK(!update::PlanReplace(W{L"agentaloud.exe", L"\\x.dll"}, L"agentaloud.exe")
             .error.empty());
  CHECK(!update::PlanReplace(W{L"agentaloud.exe:zlo"}, L"agentaloud.exe")
             .error.empty());
  // Bez EXE to nie je aktualizacia; EXE v podpriecinku sa neratá.
  const update::Plan noExe =
      update::PlanReplace(W{L"top/sub/agentaloud.exe", L"top/a.dll"}, L"agentaloud.exe");
  CHECK(!noExe.error.empty());
  CHECK(noExe.files.empty());
  CHECK(!update::PlanReplace(W{}, L"agentaloud.exe").error.empty());
}

void TestPermissionModeSwitch() {
  TEST("control: Shift+Tab meni rezim za behu");

  // Poradie cyklu je terminalove -- taky zoznam ozve aj TUI hint v binarke:
  // default -> acceptEdits -> plan -> auto -> default. bypassPermissions
  // (stdio host ho nezapne), dontAsk, neznamy a prazdny zacnu cyklus nanovo na
  // acceptEdits, aby klavesa vzdy pohla.
  CHECK_EQ(proto::NextPermissionMode("default"), std::string("acceptEdits"));
  CHECK_EQ(proto::NextPermissionMode("acceptEdits"), std::string("plan"));
  CHECK_EQ(proto::NextPermissionMode("plan"), std::string("auto"));
  CHECK_EQ(proto::NextPermissionMode("auto"), std::string("default"));
  CHECK_EQ(proto::NextPermissionMode("bypassPermissions"),
           std::string("acceptEdits"));
  CHECK_EQ(proto::NextPermissionMode("dontAsk"), std::string("acceptEdits"));
  CHECK_EQ(proto::NextPermissionMode(""), std::string("acceptEdits"));
  CHECK_EQ(proto::NextPermissionMode("nieco"), std::string("acceptEdits"));

  // Ulohy na pozadi (b8n.4): stop_task nesie task_id, background_tasks bez
  // tool_use_id znamena vsetky ulohy v popredi.  Tvary su z probe_subagents.
  {
    const proto::Json stop = proto::MakeStopTask("task-1", "a1b2");
    CHECK_EQ(stop.value("type", std::string()), std::string("control_request"));
    CHECK_EQ(stop.value("request_id", std::string()), std::string("task-1"));
    CHECK_EQ(stop["request"].value("subtype", std::string()),
             std::string("stop_task"));
    CHECK_EQ(stop["request"].value("task_id", std::string()),
             std::string("a1b2"));
    const proto::Json all = proto::MakeBackgroundTasks("task-2");
    CHECK_EQ(all["request"].value("subtype", std::string()),
             std::string("background_tasks"));
    CHECK(!all["request"].contains("tool_use_id"));
    // Zastavit vedia oba (Codex od b8n.11); Ctrl+B len Claude -- Codex
    // nema popredie, z ktoreho by sa presuvalo, a klavesa to povie.
    CHECK(proto::ClaudeCapabilities().stopTask);
    CHECK(proto::ClaudeCapabilities().backgroundNow);
    CHECK(proto::codex::CodexCapabilities().stopTask);
    CHECK(!proto::codex::CodexCapabilities().backgroundNow);
  }

  // set_model: slovo z katalogu ide tak, ako je; "default" ako null, co je
  // tvar odmerany na navrat k predvolenemu (probe_set_model, beh 1 a 2).
  const proto::Json setModel = proto::MakeSetModel("model-4", "haiku");
  CHECK_EQ(setModel.value("type", std::string()),
           std::string("control_request"));
  CHECK_EQ(setModel.value("request_id", std::string()), std::string("model-4"));
  CHECK_EQ(setModel["request"].value("subtype", std::string()),
           std::string("set_model"));
  CHECK_EQ(setModel["request"].value("model", std::string()),
           std::string("haiku"));
  const proto::Json setDefault = proto::MakeSetModel("model-5", "default");
  CHECK(setDefault["request"].contains("model"));
  CHECK(setDefault["request"]["model"].is_null());
  CHECK(proto::ClaudeCapabilities().switchModel);
  CHECK(proto::ClaudeCapabilities().switchModelInTurn);

  // Effort: set_effort neexistuje, ide cez apply_flag_settings; prazdny ako
  // null je navrat k predvolenemu (probe_claude_effort).
  const proto::Json setEffort = proto::MakeSetEffort("effort-6", "xhigh");
  CHECK_EQ(setEffort.value("type", std::string()),
           std::string("control_request"));
  CHECK_EQ(setEffort.value("request_id", std::string()),
           std::string("effort-6"));
  CHECK_EQ(setEffort["request"].value("subtype", std::string()),
           std::string("apply_flag_settings"));
  CHECK_EQ(setEffort["request"]["settings"].value("effortLevel", std::string()),
           std::string("xhigh"));
  const proto::Json clearEffort = proto::MakeSetEffort("effort-7", "");
  CHECK(clearEffort["request"]["settings"].contains("effortLevel"));
  CHECK(clearEffort["request"]["settings"]["effortLevel"].is_null());
  CHECK(proto::ClaudeCapabilities().switchEffort);
  CHECK(proto::ClaudeCapabilities().switchEffortInTurn);
  // Stupen z prikazoveho riadka: posledny vyhrava, bez hodnoty nie je.
  CHECK_EQ(proto::StartupEffort({}), std::string());
  CHECK_EQ(proto::StartupEffort({L"--effort"}), std::string());
  CHECK_EQ(proto::StartupEffort({L"--effort", L"low", L"--effort", L"high"}),
           std::string("high"));

  // Pokracovanie rozhovoru: vsetky styri tvary, vlastne --session-id nie.
  CHECK(!proto::ResumesConversation({}));
  CHECK(proto::ResumesConversation({L"--resume"}));
  CHECK(proto::ResumesConversation({L"--model", L"opus", L"-r", L"abc"}));
  CHECK(proto::ResumesConversation({L"--continue"}));
  CHECK(proto::ResumesConversation({L"-c"}));
  CHECK(!proto::ResumesConversation({L"--session-id", L"abc"}));
  // Ktory rozhovor: posledny vyhrava, holy --resume a --continue nedaju nic.
  CHECK_EQ(proto::ResumedConversation({}), std::wstring());
  CHECK_EQ(proto::ResumedConversation({L"--resume"}), std::wstring());
  CHECK_EQ(proto::ResumedConversation({L"--continue"}), std::wstring());
  CHECK_EQ(proto::ResumedConversation({L"--resume", L"abc"}),
           std::wstring(L"abc"));
  CHECK_EQ(proto::ResumedConversation({L"-r", L"abc", L"--resume", L"def"}),
           std::wstring(L"def"));
  CHECK_EQ(proto::ResumedConversation({L"--resume", L"abc", L"--resume"}),
           std::wstring(L"abc"));
  // Tvary, ktore CLI (commander) berie tiez: --volba=hodnota a zlepene -rX.
  // -r=X da "=X", lebo tak to cita aj CLI.
  CHECK(proto::ResumesConversation({L"--resume=abc"}));
  CHECK(proto::ResumesConversation({L"-rabc"}));
  CHECK(!proto::ResumesConversation({L"--resumes"}));
  CHECK_EQ(proto::ResumedConversation({L"--resume=abc"}),
           std::wstring(L"abc"));
  CHECK_EQ(proto::ResumedConversation({L"-rabc"}), std::wstring(L"abc"));
  CHECK_EQ(proto::ResumedConversation({L"-r=abc"}), std::wstring(L"=abc"));
  CHECK_EQ(proto::ResumedConversation({L"--resume=abc", L"--resume="}),
           std::wstring(L"abc"));
  CHECK_EQ(proto::StartupEffort({L"--effort=high"}), std::string("high"));
  CHECK_EQ(proto::OptionValues({L"--session-id=abc"}, L"--session-id"),
           std::vector<std::wstring>{L"abc"});
  CHECK(proto::OptionValues({L"--session-idx"}, L"--session-id").empty());
  CHECK_EQ(proto::OptionValues({L"--model", L"opus", L"--model"}, L"--model"),
           (std::vector<std::wstring>{L"opus", L""}));

  // Poziadavka: subtype set_permission_mode a holy mod.
  const proto::Json request = proto::MakeSetPermissionMode("mode-3", "plan");
  CHECK_EQ(request.value("type", std::string()), std::string("control_request"));
  CHECK_EQ(request.value("request_id", std::string()), std::string("mode-3"));
  CHECK_EQ(request["request"].value("subtype", std::string()),
           std::string("set_permission_mode"));
  CHECK_EQ(request["request"].value("mode", std::string()), std::string("plan"));

  // Odpoved: headless CLI ozve mod spat pod dvojitym `response` (rovnake
  // hniezdenie ako odpoved na initialize). Odmerane 2026-09-05, lkk.6.1.
  std::string requestId;
  std::string mode;
  CHECK(proto::ParseSetPermissionModeResponse(
      proto::Json::parse(R"({
        "type": "control_response",
        "response": {
          "subtype": "success",
          "request_id": "mode-3",
          "response": {"mode": "plan"}
        }
      })"),
      &requestId, &mode));
  CHECK_EQ(requestId, std::string("mode-3"));
  CHECK_EQ(mode, std::string("plan"));

  // Hostitel, ktory nie je headless, smie potvrdit prazdnym objektom -- stale
  // je to uspech, len sa mod neozval a volajuci si necha ten, o ktory ziadal.
  std::string ackId;
  std::string ackMode;
  CHECK(proto::ParseSetPermissionModeResponse(
      proto::Json::parse(R"({
        "type": "control_response",
        "response": {"subtype": "success", "request_id": "mode-4"}
      })"),
      &ackId, &ackMode));
  CHECK_EQ(ackId, std::string("mode-4"));
  CHECK_EQ(ackMode, std::string());

  // Chybova odpoved a odpoved na nieco ine nie su potvrdenie.
  std::string dummy;
  std::string dummyMode;
  CHECK(!proto::ParseSetPermissionModeResponse(
      proto::Json::parse(R"({
        "type": "control_response",
        "response": {"subtype": "error", "request_id": "mode-3",
                     "error": "unrecognized mode"}
      })"),
      &dummy, &dummyMode));
  CHECK(!proto::ParseSetPermissionModeResponse(
      proto::Json::parse(R"({"type": "control_request"})"), &dummy, &dummyMode));
}

// Zaznamy v tvare, v akom ich CLI 2.1.267 naozaj poslalo sonde 2026-09-11
// (--permission-mode plan --model opusplan, potom set_permission_mode auto
// a plan). Pomocniky, aby test citat ako poradie udalosti, nie ako JSON.
proto::Json ModeStatus(const char* mode) {
  proto::Json record = proto::Json::parse(
      R"({"type": "system", "subtype": "status", "status": null})");
  record["permissionMode"] = mode;
  return record;
}

proto::Json ModeAnswer(const char* id, const char* echoed) {
  proto::Json record = proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "success", "response": {}}
  })");
  record["response"]["request_id"] = id;
  if (echoed != nullptr) record["response"]["response"]["mode"] = echoed;
  return record;
}

proto::Json ModeRefusal(const char* id) {
  proto::Json record = proto::Json::parse(
      R"({"type": "control_response", "response": {"subtype": "error"}})");
  record["response"]["request_id"] = id;
  return record;
}

void TestPermissionModeReports() {
  TEST("control: system/status hlasi kazdu zmenu rezimu, aj tu od CLI");

  // Presne tento zaznam prisiel za potvrdenim set_permission_mode. Posiela ho
  // CLI pri KAZDEJ zmene (onPermissionModeChanged), teda aj po schvaleni
  // ExitPlanMode -- a appka ho do claude-gui-lkk.41 necitala.
  std::string mode;
  CHECK(proto::ParsePermissionModeReport(
      proto::Json::parse(R"({"type": "system", "subtype": "status",
                             "status": null, "permissionMode": "auto",
                             "uuid": "u", "session_id": "s"})"),
      &mode));
  CHECK_EQ(mode, std::string("auto"));

  // system/init nesie rezim na zaciatku kazdeho tahu.
  std::string atInit;
  CHECK(proto::ParsePermissionModeReport(
      proto::Json::parse(R"({"type": "system", "subtype": "init",
                             "model": "claude-sonnet-5",
                             "permissionMode": "plan"})"),
      &atInit));
  CHECK_EQ(atInit, std::string("plan"));

  // Status bez rezimu (poziadavka na API, kompaktovanie) nie je hlasenie.
  std::string none;
  CHECK(!proto::ParsePermissionModeReport(
      proto::Json::parse(
          R"({"type": "system", "subtype": "status", "status": "requesting"})"),
      &none));
  CHECK(!proto::ParsePermissionModeReport(
      proto::Json::parse(R"({"type": "system", "subtype": "thinking_tokens",
                             "permissionMode": "plan"})"),
      &none));
  CHECK(none.empty());
}

// Tvary zaznamov z tools/probe_midturn.notes.md a z merania 20. 10. 2026.
void TestPendingPrompts() {
  TEST("control: prompt pocas tahu -- result konci vsetko, len ked nic necaka");
  const proto::Json echo = proto::Json::parse(
      R"({"type": "user", "isReplay": true, "uuid": "u1",
          "message": {"role": "user",
                      "content": [{"type": "text", "text": "dva"}]}})");
  // Ten isty tvar, ale bez isReplay: CLI ho pise po preruseni.
  const proto::Json interrupted = proto::Json::parse(
      R"({"type": "user", "message": {"role": "user", "content":
          [{"type": "text", "text": "[Request interrupted by user]"}]}})");
  const proto::Json toolResult = proto::Json::parse(
      R"({"type": "user", "message": {"role": "user", "content":
          [{"type": "tool_result", "tool_use_id": "t", "content": "ok"}]}})");

  // Vstrebany: echo pride pred result.
  proto::PendingPrompts absorbed;
  absorbed.Sent("jeden");
  absorbed.Observe(echo);
  absorbed.Sent("dva");
  absorbed.Observe(toolResult);
  CHECK(absorbed.waiting());
  absorbed.Observe(echo);
  CHECK(!absorbed.waiting());

  // Zaradeny za tah, alebo prezil prerusenie: pri result este caka.
  proto::PendingPrompts queued;
  queued.Sent("jeden");
  queued.Observe(echo);
  queued.Sent("dva");
  queued.Observe(interrupted);
  CHECK(queued.waiting());
  queued.Observe(echo);
  CHECK(!queued.waiting());

  // Lokalny prikaz sa neozve nikdy -- keby sa ratal, tah by neskoncil.
  proto::PendingPrompts local;
  local.Sent("/clear");
  local.Sent("  /context");
  CHECK(!local.waiting());
  // Echo navyse nesmie ist do minusu.
  local.Observe(echo);
  local.Sent("tri");
  CHECK(local.waiting());
  local.Clear();
  CHECK(!local.waiting());

  // Ozvena set_model je tiez isReplay, ale prompt to nie je: keby sa ratala,
  // result by ukoncil tah s promptom, ktory este caka. Tvar z
  // tools/probe_set_model.notes.md (2.1.304, beh 2).
  proto::PendingPrompts model;
  model.Sent("jeden");
  model.Observe(proto::Json::parse(
      R"({"type": "user", "isReplay": true, "parent_tool_use_id": null,
          "message": {"role": "user", "content":
          "<local-command-stdout>Set model to `haiku (claude-haiku-5-5)`</local-command-stdout>"}})"));
  CHECK(model.waiting());
  model.Observe(echo);
  CHECK(!model.waiting());
}

void TestCodexSteers() {
  TEST("codex: steer bez echa sa po turn/completed posle znova");
  // Tvar echa z tools/probe_codex_midturn.notes.md (Codex 0.160).
  auto echo = [](const char* method, const char* text) {
    proto::Json message = proto::Json::parse(
        R"({"params": {"item": {"type": "userMessage", "id": "i",
            "clientId": null, "content": [{"type": "text",
            "text_elements": []}]}, "threadId": "t", "turnId": "T"}})");
    message["method"] = method;
    message["params"]["item"]["content"][0]["text"] = text;
    return message;
  };

  proto::codex::Steers steers;
  steers.Sent("jeden");
  steers.Sent("dva");
  steers.Sent("tri");
  // item/started sa nerata, inak by sa jedno echo zaratalo dvakrat.
  steers.Observe(echo("item/started", "dva"));
  steers.Observe(echo("item/completed", "dva"));
  // Prvy prompt tahu (turn/start) ma tiez echo, ale v zozname nie je.
  steers.Observe(echo("item/completed", "nieco ine"));
  CHECK(steers.Forget("tri"));
  CHECK(!steers.Forget("tri"));
  CHECK(!steers.empty());
  const std::vector<std::string> dropped = steers.TakeDropped();
  CHECK_EQ(dropped.size(), size_t{1});
  CHECK_EQ(dropped[0], std::string("jeden"));
  CHECK(steers.empty());
  // Zamietnutie, ktore pride po turn/completed, uz nema co poslat znova.
  CHECK(!steers.Forget("jeden"));
}

void TestPermissionModeTracker() {
  TEST("control: rezim sleduje CLI, nie len nas Shift+Tab");

  // Pred handshakom: rezim z prikazoveho riadku. Bez neho sa prvy Shift+Tab
  // v projekte s bd prime hookom (handshake ~20 s) cykloval od prazdna, teda
  // z plan do acceptEdits.
  proto::PermissionModeTracker tracker;
  tracker.Seed("plan");
  CHECK_EQ(tracker.current(), std::string("plan"));
  CHECK_EQ(proto::NextPermissionMode(tracker.current()), std::string("auto"));

  // Bez --permission-mode a bez handshaku sa rezim nevie -- zavisi od settings.
  proto::PermissionModeTracker unknown;
  unknown.Seed("");
  CHECK(unknown.current().empty());
  unknown.Observe(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "success", "request_id": "init-1",
                 "response": {"current_permission_mode": "auto"}}
  })"));
  CHECK_EQ(unknown.current(), std::string("auto"));

  // Shift+Tab: hned novy rezim. Hlasenie, ktore pride kym odpoved nie je --
  // system/init tahu, ktory CLI zacalo pred nasou poziadavkou -- ho nesmie
  // vratit, inak by citatel pocul "auto" a bar by hovoril plan.
  tracker.Requested("mode-2", "auto");
  CHECK_EQ(tracker.current(), std::string("auto"));
  tracker.Observe(proto::Json::parse(
      R"({"type": "system", "subtype": "init", "permissionMode": "plan"})"));
  CHECK_EQ(tracker.current(), std::string("auto"));
  tracker.Observe(ModeAnswer("mode-2", "auto"));
  tracker.Observe(ModeStatus("auto"));
  CHECK_EQ(tracker.current(), std::string("auto"));

  // Zmena, ktoru urobilo CLI samo: schvalene ExitPlanMode, auto zhodene
  // branou. Pride len ako system/status.
  tracker.Observe(ModeStatus("default"));
  CHECK_EQ(tracker.current(), std::string("default"));
  CHECK_EQ(proto::NextPermissionMode(tracker.current()),
           std::string("acceptEdits"));

  // Odmietnutie: spat na posledne slovo CLI.
  tracker.Requested("mode-3", "acceptEdits");
  tracker.Observe(ModeRefusal("mode-3"));
  CHECK_EQ(tracker.current(), std::string("default"));

  // Dve rychle stlacenia, obe odmietnute. Stara verzia sa po druhom vracala na
  // optimisticku hodnotu prveho, ktore tiez neprislo.
  tracker.Requested("mode-4", "acceptEdits");
  tracker.Requested("mode-5", "plan");
  tracker.Observe(ModeRefusal("mode-4"));
  CHECK_EQ(tracker.current(), std::string("plan"));  // stale novsie stoji
  tracker.Observe(ModeRefusal("mode-5"));
  CHECK_EQ(tracker.current(), std::string("default"));

  // Dve rychle stlacenia, prve prejde a druhe nie: vysledok je prve.
  tracker.Requested("mode-6", "acceptEdits");
  tracker.Requested("mode-7", "plan");
  tracker.Observe(ModeAnswer("mode-6", "acceptEdits"));
  tracker.Observe(ModeStatus("acceptEdits"));
  CHECK_EQ(tracker.current(), std::string("plan"));
  tracker.Observe(ModeRefusal("mode-7"));
  CHECK_EQ(tracker.current(), std::string("acceptEdits"));

  // Hostitel, ktory potvrdi prazdnym objektom: plati to, o co sa ziadalo.
  tracker.Requested("mode-8", "plan");
  tracker.Observe(ModeAnswer("mode-8", nullptr));
  CHECK_EQ(tracker.current(), std::string("plan"));

  // Odpoved na nieco ine nez zmenu rezimu -- napr. na prerusenie -- rezim
  // nehybe, ani ked je uspesna.
  tracker.Requested("mode-9", "auto");
  tracker.Observe(ModeAnswer("stop-10", nullptr));
  CHECK_EQ(tracker.current(), std::string("auto"));
  tracker.Observe(ModeRefusal("stop-11"));
  CHECK_EQ(tracker.current(), std::string("auto"));
}

// Z plan isiel Shift+Tab vzdy na auto; ked ho CLI odmietlo, tracker vratil
// plan a dalsie stlacenie skusilo auto znova -- z planovania sa klavesou
// nedalo odist (claude-gui-lkk.46). Odmietnuty rezim sa preto pamata do konca
// session a cyklus ho preskoci.
void TestRefusedModeIsSkipped() {
  TEST("control: rezim, ktory CLI odmietlo, Shift+Tab preskoci");

  proto::PermissionModeTracker tracker;
  tracker.Seed("plan");
  tracker.Requested("mode-1", "auto");
  // Odpoved doslova, s permissions.disableAutoMode "disable"
  // (tools/probe_mode.py, 2026-10-08).
  tracker.Observe(proto::Json::parse(R"({"type": "control_response",
    "response": {"subtype": "error", "request_id": "mode-1",
      "error": "Cannot set permission mode to auto: auto mode disabled by settings",
      "error_code": "auto_mode_settings"}})"));
  CHECK_EQ(tracker.current(), std::string("plan"));
  // Rezim je po odmietnuti ten isty ako pred stlacenim, a ClaudeBackend ho
  // aj tak musi ohlasit -- panel sa na klavese posunul na auto.
  CHECK(proto::IsModeAnswer(ModeRefusal("mode-1")));
  CHECK(proto::IsModeAnswer(ModeAnswer("mode-1", "plan")));
  CHECK(!proto::IsModeAnswer(ModeRefusal("stop-1")));
  CHECK(!proto::IsModeAnswer(ModeStatus("plan")));
  CHECK_EQ(tracker.refused().size(), size_t(1));
  CHECK_EQ(tracker.refused()[0], std::string("auto"));

  const agent::Capabilities claude = proto::ClaudeCapabilities();
  CHECK_EQ(agent::NextMode(claude, "plan", tracker.refused()),
           std::string("default"));
  // Zvysok cyklu ide dalej, len bez auto.
  CHECK_EQ(agent::NextMode(claude, "default", tracker.refused()),
           std::string("acceptEdits"));
  // Mimo cyklu sa zacina na acceptEdits ako vzdy, a ked je odmietnuty aj ten,
  // ide sa dalej po cykle.
  CHECK_EQ(agent::NextMode(claude, "dontAsk", {"acceptEdits"}),
           std::string("plan"));

  // Odmietnutie starsej z dvoch poziadaviek je tiez odmietnutie jej rezimu,
  // hoci current() neurovna.
  tracker.Requested("mode-2", "default");
  tracker.Requested("mode-3", "acceptEdits");
  tracker.Observe(ModeRefusal("mode-2"));
  CHECK_EQ(tracker.refused().size(), size_t(2));
  CHECK_EQ(tracker.refused()[1], std::string("default"));
  // To iste odmietnutie dvakrat sa nezapise dvakrat.
  tracker.Requested("mode-4", "auto");
  tracker.Observe(ModeRefusal("mode-4"));
  CHECK_EQ(tracker.refused().size(), size_t(2));
  // Uspech zoznam nemeni.
  tracker.Requested("mode-5", "plan");
  tracker.Observe(ModeAnswer("mode-5", "plan"));
  CHECK_EQ(tracker.refused().size(), size_t(2));

  // Ked je odmietnute vsetko ostatne, klavesa nema kam -- prazdne, nie
  // rezim, ktory uz raz neprisiel.
  CHECK_EQ(agent::NextMode(claude, "plan", {"default", "acceptEdits", "auto"}),
           std::string());
}

void TestAnsweringModel() {
  TEST("events: model je ten, ktory odpoveda, nie ten zo system/init");

  // Pri --model opusplan v rezime plan hovori system/init claude-sonnet-5
  // a vsetky assistant zaznamy toho isteho tahu claude-opus-5 (odmerane
  // 2026-09-11, claude-gui-lkk.40). Stream posiela parent_tool_use_id: null.
  std::string model;
  CHECK(proto::ParseAnsweringModel(
      proto::Json::parse(R"({"type": "assistant", "parent_tool_use_id": null,
                             "message": {"model": "claude-opus-5",
                                         "content": []}})"),
      &model));
  CHECK_EQ(model, std::string("claude-opus-5"));

  // Zaznam z disku (--resume) pole nema vobec a je to stale hlavna
  // konverzacia -- sidechainy zahodil uz ReadSessionRecords.
  std::string fromDisk;
  CHECK(proto::ParseAnsweringModel(
      proto::Json::parse(R"({"type": "assistant", "isSidechain": false,
                             "message": {"model": "claude-sonnet-5"}})"),
      &fromDisk));
  CHECK_EQ(fromDisk, std::string("claude-sonnet-5"));

  // Subagent moze bezat na inom modeli a session tym modelom nie je.
  std::string untouched = "claude-opus-5";
  CHECK(!proto::ParseAnsweringModel(
      proto::Json::parse(R"({"type": "assistant",
                             "parent_tool_use_id": "toolu_01",
                             "message": {"model": "claude-haiku-4-5"}})"),
      &untouched));
  // Nahradna sprava, ktoru CLI vyrobilo samo (chyba API, preruseny tah).
  // V korpuse je ako model "<synthetic>".
  CHECK(!proto::ParseAnsweringModel(
      proto::Json::parse(R"({"type": "assistant", "parent_tool_use_id": null,
                             "message": {"model": "<synthetic>"}})"),
      &untouched));
  CHECK(!proto::ParseAnsweringModel(
      proto::Json::parse(R"({"type": "user", "message": {"model": "x"}})"),
      &untouched));
  CHECK_EQ(untouched, std::string("claude-opus-5"));
}

// Kolko udalosti druhu T je v davke.
template <typename T>
size_t CountOf(const std::vector<agent::Event>& events) {
  size_t count = 0;
  for (const agent::Event& event : events) {
    if (std::holds_alternative<T>(event)) ++count;
  }
  return count;
}

// Posledny ModelChanged v davke, alebo prazdny retazec.
std::string ModelIn(const std::vector<agent::Event>& events) {
  std::string model;
  for (const agent::Event& event : events) {
    if (const auto* changed = std::get_if<agent::ModelChanged>(&event)) {
      model = changed->model;
    }
  }
  return model;
}

void TestTranslatorModelAndTurn() {
  TEST("translate: model, koniec tahu a limit -- co predtym citala pane sama");

  // Invariant 21 na zaznamoch: opusplan v plan.  system/init hovori Sonnet,
  // odpoveda Opus, a dalsi system/init ho uz nesmie vratit.
  proto::Translator translator;
  translator.SeedModel("opusplan");
  const auto init = proto::Json::parse(R"({"type": "system",
      "subtype": "init", "cwd": "C:/p", "model": "claude-sonnet-5"})");
  const auto opus = proto::Json::parse(R"({"type": "assistant",
      "parent_tool_use_id": null,
      "message": {"model": "claude-opus-5", "content": []}})");

  std::vector<agent::Event> events = translator.Translate(init);
  CHECK_EQ(CountOf<agent::WorkingDirectory>(events), size_t{1});
  CHECK_EQ(ModelIn(events), std::string("claude-sonnet-5"));
  // init otvara kazdy tah, aj ten, ktory CLI zacne samo po dobehnuti ulohy
  // na pozadi (claude-gui-lkk.5.23) -- iny znak jeho zaciatku v streame nie je.
  CHECK_EQ(CountOf<agent::TurnStarted>(events), size_t{1});
  CHECK_EQ(CountOf<agent::TurnStarted>(translator.Translate(init)), size_t{1});
  CHECK_EQ(ModelIn(translator.Translate(opus)), std::string("claude-opus-5"));
  // Druhy tah: init znova so Sonnetom -- uz nie.
  CHECK_EQ(CountOf<agent::ModelChanged>(translator.Translate(init)), size_t{0});
  // Ten isty model znova nie je zmena.
  CHECK_EQ(CountOf<agent::ModelChanged>(translator.Translate(opus)), size_t{0});
  // Subagent na inom modeli session nemeni.
  CHECK_EQ(CountOf<agent::ModelChanged>(translator.Translate(
               proto::Json::parse(R"({"type": "assistant",
                   "parent_tool_use_id": "toolu_01",
                   "message": {"model": "claude-haiku-4-5", "content": []}})"))),
           size_t{0});
  // Po schvaleni ExitPlanMode ten isty tah pokracuje na Sonnete, a to uz
  // povedal assistant, nie system/init.
  CHECK_EQ(ModelIn(translator.Translate(proto::Json::parse(
               R"({"type": "assistant", "parent_tool_use_id": null,
                   "message": {"model": "claude-sonnet-5", "content": []}})"))),
           std::string("claude-sonnet-5"));

  // Premyslanie je znak zivota, nie blok.
  CHECK_EQ(CountOf<agent::ThinkingTick>(translator.Translate(proto::Json::parse(
               R"({"type": "system", "subtype": "thinking_tokens"})"))),
           size_t{1});

  // Koniec tahu: usage PRED TurnEnded, aby koniec tahu hovoril o tahu, ktoreho
  // cisla uz su znama.  Usage sa cita pre model, ktory bezi -- tu Sonnet.
  events = translator.Translate(proto::Json::parse(R"({"type": "result",
      "subtype": "success", "total_cost_usd": 0,
      "modelUsage": {
        "claude-sonnet-5": {"costUSD": 0.5, "inputTokens": 10,
                            "outputTokens": 20, "contextWindow": 200000},
        "claude-opus-5": {"costUSD": 0.1, "inputTokens": 1,
                          "outputTokens": 2, "contextWindow": 500000}}})"));
  CHECK_EQ(events.size(), size_t{2});
  const auto* usage = std::get_if<agent::UsageChanged>(&events[0]);
  CHECK(usage != nullptr);
  const auto* ended = std::get_if<agent::TurnEnded>(&events[1]);
  CHECK(ended != nullptr);
  if (usage != nullptr) {
    CHECK_EQ(usage->usage.contextWindow, 200000LL);
    CHECK_EQ(usage->usage.outputTokens, 22LL);
    // Na predplatnom je uctovana cena skutocna nula, nie chybajuce cislo.
    CHECK(usage->usage.billedUsd.has_value());
    CHECK(usage->usage.listUsd.has_value());
  }
  if (ended != nullptr) {
    CHECK(ended->outcome == agent::TurnOutcome::Completed);
  }

  // Preruseny tah (odmerane: error_during_execution + aborted_streaming).
  events = translator.Translate(proto::Json::parse(R"({"type": "result",
      "subtype": "error_during_execution",
      "terminal_reason": "aborted_streaming"})"));
  CHECK_EQ(CountOf<agent::TurnEnded>(events), size_t{1});
  if (!events.empty()) {
    const auto* aborted = std::get_if<agent::TurnEnded>(&events.back());
    CHECK(aborted != nullptr &&
          aborted->outcome == agent::TurnOutcome::Interrupted);
  }

  // Limit: okna podla dlzky, nie podla slova CLI.
  events = translator.Translate(proto::Json::parse(R"({
    "type": "rate_limit_event",
    "rate_limit_info": {
      "status": "allowed_warning", "rateLimitType": "five_hour",
      "utilization": 0.42, "resetsAt": 1700000000,
      "unifiedWindows": {
        "five_hour": {"utilization": 0.42, "resetsAt": 1700000000},
        "seven_day": {"utilization": 0.13, "resetsAt": 1700400000}}}})"));
  CHECK_EQ(events.size(), size_t{1});
  const auto* limit = events.empty()
                          ? nullptr
                          : std::get_if<agent::RateLimitChanged>(&events[0]);
  CHECK(limit != nullptr);
  if (limit != nullptr) {
    // allowed_warning nie je stav: chodi uz pri ~75 % (claude-gui-1mh).
    CHECK(limit->state == agent::LimitState::Ok);
    CHECK_EQ(limit->windows.size(), size_t{2});
    if (limit->windows.size() == 2) {
      CHECK_EQ(limit->windows[0].minutes, 300);
      CHECK_EQ(limit->windows[1].minutes, 7 * 24 * 60);
    }
    CHECK_EQ(limit->resetsAt, 1700000000LL);
  }

  // Od prahu varovania tyzdenneho limitu hovori zaznam o seven_day a horne
  // resetsAt je tyzdenne. Stavovy riadok ma aj tak povedat obnovu 5 h okna
  // (claude-gui-lkk.70), a to vie, len ked ma kazde okno vlastny cas.
  events = translator.Translate(proto::Json::parse(R"({
    "type": "rate_limit_event",
    "rate_limit_info": {
      "status": "allowed_warning", "rateLimitType": "seven_day",
      "utilization": 0.81, "resetsAt": 1700400000,
      "unifiedWindows": {
        "five_hour": {"utilization": 0.32, "resetsAt": 1700000000},
        "seven_day": {"utilization": 0.81, "resetsAt": 1700400000}}}})"));
  const auto* weekly = events.empty()
                           ? nullptr
                           : std::get_if<agent::RateLimitChanged>(&events[0]);
  CHECK(weekly != nullptr);
  if (weekly != nullptr && weekly->windows.size() == 2) {
    CHECK_EQ(weekly->windows[0].resetsAt, 1700000000LL);
    CHECK_EQ(weekly->windows[1].resetsAt, 1700400000LL);
    CHECK_EQ(agent::ResetToSay(*weekly), 1700000000LL);
  }

  // Odpoved na get_usage bez cisel ukonci F6 vetou, nie tichom
  // (claude-gui-lkk.5.34); cudzia odpoved nie.
  events = translator.Translate(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "success", "request_id": "usage-7",
                 "response": {"rate_limits_available": false,
                              "rate_limits": null}}})"));
  CHECK_EQ(CountOf<agent::RateLimitUnavailable>(events), size_t{1});
  events = translator.Translate(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "error", "request_id": "usage-8",
                 "error": "get_usage is not supported in this context"}})"));
  CHECK_EQ(CountOf<agent::RateLimitUnavailable>(events), size_t{1});
  events = translator.Translate(proto::Json::parse(R"({
    "type": "control_response",
    "response": {"subtype": "success", "request_id": "init-1",
                 "response": {}}})"));
  CHECK_EQ(CountOf<agent::RateLimitUnavailable>(events), size_t{0});
}

void TestResetToSayPicksShortestUnlessExhausted() {
  agent::RateLimitChanged limit;
  limit.windows = {{300, 0.32, 1000}, {7 * 24 * 60, 0.81, 9000}};
  limit.resetsAt = 9000;
  CHECK_EQ(agent::ResetToSay(limit), 1000LL);

  // Vycerpany tyzdenny: 5 h okno nepomoze, plati to, co CLI povedalo.
  limit.state = agent::LimitState::Exhausted;
  CHECK_EQ(agent::ResetToSay(limit), 9000LL);

  // Codex nepovie, ktore okno odmietlo, povie to plne okno.
  limit.resetsAt = 0;
  limit.windows[1].used = 1;
  CHECK_EQ(agent::ResetToSay(limit), 9000LL);

  // Okna bez casu: zostava horny cas.
  agent::RateLimitChanged bare;
  bare.resetsAt = 5000;
  bare.windows = {{300, 0.5, 0}};
  CHECK_EQ(agent::ResetToSay(bare), 5000LL);
}

void TestLongResetToSayIsTheWeekUnlessAlreadySaid() {
  agent::RateLimitChanged limit;
  limit.windows = {{7 * 24 * 60, 0.81, 9000}, {300, 0.32, 1000}};
  const agent::LimitWindow* week = agent::LongResetToSay(limit);
  CHECK(week != nullptr);
  if (week != nullptr) CHECK_EQ(week->resetsAt, 9000LL);

  // Vycerpany tyzden uz hovori ResetToSay, druhy raz nie.
  limit.state = agent::LimitState::Exhausted;
  limit.resetsAt = 9000;
  CHECK(agent::LongResetToSay(limit) == nullptr);

  // Jedine okno je to iste, co povie ResetToSay.
  agent::RateLimitChanged one;
  one.windows = {{300, 0.5, 1000}};
  CHECK(agent::LongResetToSay(one) == nullptr);

  // Tyzden bez casu sa nehovori.
  agent::RateLimitChanged unknown;
  unknown.windows = {{300, 0.5, 1000}, {7 * 24 * 60, 0.2, 0}};
  CHECK(agent::LongResetToSay(unknown) == nullptr);
}

void TestUsageParsing() {
  TEST("events: cena a tokeny sa citaju z modelUsage, nie z usage");
  // Tvar je odpozorovany z tests/fixtures/basic.jsonl, nie vymysleny. Podstatne
  // je, ze modelUsage je KUMULATIVNE za celu session (outputTokens ide 348,
  // 598, 863, 1198), kym top-level usage patri poslednej sprave (348, 250,
  // 265, 335). Keby sa scitavali zaznamy, session by sa zapocitala tolkokrat,
  // kolko mala tahov -- a tichym vysledkom by bola prilis vysoka cena.
  proto::Json result = proto::Json::parse(R"({
    "type": "result",
    "total_cost_usd": 0,
    "usage": {"input_tokens": 18, "output_tokens": 335},
    "modelUsage": {
      "claude-haiku-4-5-20251001": {
        "costUSD": 0.045, "inputTokens": 72, "outputTokens": 1198,
        "cacheReadInputTokens": 97063, "cacheCreationInputTokens": 14781,
        "thinkingTokens": 756, "contextWindow": 200000
      },
      "claude-opus-5": {
        "costUSD": 0.1, "inputTokens": 8, "outputTokens": 2,
        "cacheReadInputTokens": 0, "cacheCreationInputTokens": 0,
        "thinkingTokens": 0, "contextWindow": 500000
      }
    }
  })");
  proto::Usage usage;
  CHECK(proto::ParseUsage(result, "claude-haiku-4-5-20251001", &usage));
  // Scitane cez modely: session sa da prepnut a potom ani jeden zaznam nie je
  // cela pravda.
  CHECK(usage.listUsd > 0.1449 && usage.listUsd < 0.1451);
  CHECK_EQ(usage.outputTokens, 1200LL);
  CHECK_EQ(usage.inputTokens, 80LL);
  CHECK_EQ(usage.cacheReadTokens, 97063LL);
  CHECK_EQ(usage.cacheCreationTokens, 14781LL);
  CHECK_EQ(usage.thinkingTokens, 756LL);
  // Uctovana cena je na predplatnom nula, a nesmie sa tvarit, ze je to cena
  // z cennika -- preto su to dve polia a nie jedno.
  CHECK(usage.billedUsd == 0);
  // Okno sa NESCITAVA: je to strop, nie mnozstvo. Pomenovany model rozhoduje,
  // aj ked ten druhy ma vacsie -- inak by session s podagentom hlasila cudzie
  // okno.
  CHECK_EQ(usage.contextWindow, 200000LL);

  // Bez mena modelu zostava najvacsie okno: pri jednom modeli je to to iste
  // cislo, pri dvoch aspon nie vymyslene.
  proto::Usage unnamed;
  CHECK(proto::ParseUsage(result, "", &unnamed));
  CHECK_EQ(unnamed.contextWindow, 500000LL);

  // Zaznam bez modelUsage: cena z total_cost_usd sama o sebe staci.
  proto::Usage billed;
  CHECK(proto::ParseUsage(
      proto::Json::parse(R"({"type": "result", "total_cost_usd": 0.5})"), "",
      &billed));
  CHECK(billed.billedUsd > 0.49 && billed.billedUsd < 0.51);
  CHECK_EQ(billed.outputTokens, 0LL);
  CHECK_EQ(billed.contextWindow, 0LL);

  // Iny typ zaznamu nie je chyba, len nie je result.
  proto::Usage ignored;
  CHECK(!proto::ParseUsage(proto::Json::parse(R"({"type": "assistant"})"), "",
                           &ignored));
  CHECK(!proto::ParseUsage(proto::Json::parse(R"({"type": "result"})"), "",
                           &ignored));
}

void TestContextTokensParsing() {
  TEST("events: kolko kontextu je zabrate, zo spravy asistenta");
  // Ako plne je okno, nehovori ziadny zaznam priamo. Cisla v 'result' su sucty
  // za celu session, takze na to nie su. Poslednej sprave asistenta sa vsak
  // poslalo vsetko, co je v kontexte, a jej 'usage' to rozpisuje na tri
  // polozky. Tvar odpozorovany z tests/fixtures/basic.jsonl.
  long long tokens = 0;
  CHECK(proto::ParseContextTokens(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"usage": {
      "input_tokens": 8,
      "cache_read_input_tokens": 14461,
      "cache_creation_input_tokens": 320,
      "output_tokens": 2
    }}
  })"), &tokens));
  // Vystup sa NEPOCITA: to, co model napisal, zabera okno az ked sa mu posle
  // spat, a vtedy uz je v niektorej z tych troch poloziek.
  CHECK_EQ(tokens, 14789LL);

  // Zaznam bez usage a zaznam ineho typu nie su chyba.
  long long ignored = -1;
  CHECK(!proto::ParseContextTokens(
      proto::Json::parse(R"({"type": "assistant", "message": {}})"), &ignored));
  CHECK(!proto::ParseContextTokens(proto::Json::parse(R"({"type": "result"})"),
                                   &ignored));
  CHECK_EQ(ignored, -1LL);
}

void TestClearResetsContext() {
  TEST("translate: /clear vynuluje kontext, nie je neznamy zaznam");
  // Odmerane 14. 10. 2026 (claude-gui-qcr): po /clear pride conversation_reset,
  // novy system/init s novym session_id a result s nulovou cenou, ale ziadny
  // assistant. Kontext by teda zostal z predosleho rozhovoru.
  const auto reset = proto::Json::parse(R"({
    "type": "conversation_reset", "trigger": "clear",
    "new_conversation_id": "fa55840b-71d2-4723-91a3-472b0d2338c8",
    "session_id": "668484e0-02e8-4d3c-9ca5-244c0b82200f"})");
  CHECK(proto::Classify(reset).kind == proto::EventKind::ConversationReset);
  const auto events = proto::TranslateRecord(reset);
  CHECK(EventsOf<agent::Unrecognised>(events).empty());
  const auto context = EventsOf<agent::ContextUsed>(events);
  CHECK_EQ(context.size(), size_t{1});
  if (!context.empty()) CHECK_EQ(context[0].tokens, 0LL);
}

void TestClearTakesNewSessionId() {
  TEST("session: po /clear plati id noveho rozhovoru, nie stare");
  // Poradie odmerane 12. 11. 2026 (CLI 2.1.322, tools/probe_local_echo.py):
  // conversation_reset a za nim background_tasks_changed este so STARYM id,
  // az potom hook a system/init s novym.  new_conversation_id resetu nie je
  // id, pod ktorym CLI rozhovor zapise.
  std::string id = "old";
  std::string resetFrom;
  proto::TrackSessionId("old", false, &id, &resetFrom);   // system/init
  CHECK(id == "old");
  proto::TrackSessionId("old", true, &id, &resetFrom);    // conversation_reset
  CHECK(id.empty());
  proto::TrackSessionId("old", false, &id, &resetFrom);   // background_tasks
  CHECK(id.empty());
  proto::TrackSessionId("", false, &id, &resetFrom);      // bez session_id
  CHECK(id.empty());
  proto::TrackSessionId("new", false, &id, &resetFrom);   // hook_started
  CHECK(id == "new");
  proto::TrackSessionId("new", false, &id, &resetFrom);   // system/init
  CHECK(id == "new");
  // Druhy /clear: stare id je uz "new".
  proto::TrackSessionId("new", true, &id, &resetFrom);
  proto::TrackSessionId("new", false, &id, &resetFrom);
  CHECK(id.empty());
  proto::TrackSessionId("third", false, &id, &resetFrom);
  CHECK(id == "third");
}

void TestNewlinesAreOneCharacter() {
  TEST("transcript: kazdy zlom riadku je prave jeden znak");
  // RichEdit pocita odstavcovy zlom ako jeden znak.  Keby text s "\r\n"
  // zostal dvojznakovy, mapa rozsahov by sa rozisla s widgetom o jeden znak
  // na kazdy riadok vystupu nastroja -- a to konci kurzorom na zlom mieste.
  model::Transcript transcript;
  transcript.AppendUserPrompt(L"prvy\r\ndruhy\rtreti\nstvrty");
  const std::wstring& text = transcript.Text();
  CHECK(text.find(L'\r') == std::wstring::npos);
  CHECK_EQ(std::count(text.begin(), text.end(), L'\n'), ptrdiff_t{4});

  // Ten isty prompt ide aj do CLI (SessionPane::SendText) a odtial do zaznamu
  // na disku, z ktoreho sa prepis obnovuje.  Musi tam ist uz normalizovany,
  // inak ma ten isty prompt na disku ine dlzky nez v prepise.
  CHECK(model::NormalizeNewlines(L"prvy\r\ndruhy\rtreti\nstvrty\r\n") ==
        L"prvy\ndruhy\ntreti\nstvrty\n");
  CHECK(model::NormalizeNewlines(L"\r\r\n") == L"\n\n");

  proto::Json assistant = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_1",
       "content": "riadok\r\nriadok\r\n"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  transcript.SetCollapsed(transcript.blocks().size() - 1, false);
  CHECK(transcript.Text().find(L'\r') == std::wstring::npos);

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
}

void TestAnsiEscapesAreStripped() {
  TEST("transcript: ANSI sekvencie z vystupu nastroja sa zahadzuju");
  // Vystup nastrojov je vystup terminalovych programov.  V korpuse 147
  // session su farby (\x1b[36;1m) aj kurzorove riadenie z progress barov
  // (\x1b[2K, \x1b[1A, \x1b[G).  Ponechane by ich NVDA citala znak po znaku.
  model::Transcript transcript;
  proto::Json result = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_1",
       "content": "\u001b[31;1mchyba\u001b[0m\n\u001b[2K\u001b[1Ghotovo"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(result));
  transcript.SetCollapsed(transcript.blocks().size() - 1, false);
  const std::wstring& text = transcript.Text();
  CHECK(text.find(L'\x1b') == std::wstring::npos);
  CHECK(text.find(L"[31;1m") == std::wstring::npos);
  // Text medzi sekvenciami zostava, aj ked su nalepene na nom.
  CHECK(text.find(L"chyba") != std::wstring::npos);
  CHECK(text.find(L"hotovo") != std::wstring::npos);

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));

  // Osamoteny ESC zahodi seba, nie znak za sebou -- v korpuse su za nim
  // obycajne znaky, nie dvojznakove sekvencie.
  model::Transcript lone;
  proto::Json odd = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [{"type": "text", "text": "pred\u001b\"po"}]}
  })");
  lone.Append(proto::TranslateRecord(odd));
  CHECK(lone.Text().find(L"pred\"po") != std::wstring::npos);
}

void TestToolPathsAreShortened() {
  TEST("transcript: cesta v zhrnuti nastroja sa kráti od zaciatku, nie od konca");
  // Pocute pri testovani cez NVDA: zhrnutie zaznelo ako "Write: C:, Users,
  // pintes, AppData, Local, Temp, claude, C--vcs-..., f3a7ea6b-38b1-4427-88"
  // a tam skoncilo -- limit odrezal nazov suboru, cize jedine, co citatel
  // chcel vediet.
  model::Transcript transcript;
  proto::Json init = proto::Json::parse(R"({
    "type": "system", "subtype": "init", "cwd": "C:/projekt/appka"
  })");
  transcript.Append(proto::TranslateRecord(init));

  proto::Json call = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_1", "name": "Write",
       "input": {"file_path": "C:\\projekt\\appka\\src\\model\\transcript.cpp"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(call));
  // Opacne lomky proti lomkam a velke pismena proti malym: to iste miesto.
  CHECK_EQ(transcript.blocks().back().summary,
           std::wstring(L"Write: src\\model\\transcript.cpp"));

  // Mimo projektu sa odreze zaciatok a nazov suboru zostane.
  proto::Json outside = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_2", "name": "Read",
       "input": {"file_path": "C:\\Users\\niekto\\AppData\\Local\\Temp\\hlboko\\este\\hlbsie\\a\\b\\c\\dolezity_subor.txt"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(outside));
  const std::wstring& summary = transcript.blocks().back().summary;
  CHECK(summary.find(L"dolezity_subor.txt") != std::wstring::npos);
  CHECK(summary.find(L"...") == size_t{6});  // hned za "Read: "

  // Susedny priecinok s tou istou predponou v projekte nie je.
  proto::Json sibling = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_3", "name": "Read",
       "input": {"file_path": "C:\\projekt\\appka2\\x.cpp"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(sibling));
  CHECK_EQ(transcript.blocks().back().summary,
           std::wstring(L"Read: C:\\projekt\\appka2\\x.cpp"));
}

// Codex pise odkazy na subory ako markdown s absolutnou cestou (zo zaznamov
// v ~/.codex/sessions, 11. 10. 2026): "[window.h](/C:/vcs/.../window.h)".
// Jeho appka ukaze len popis, citacka u nas precitala celu cestu.
void TestProjectLinksBecomeRelativePaths() {
  TEST("transcript: odkaz na subor projektu v odpovedi je relativna cesta");
  const auto answer = [](const std::string& text) {
    model::Transcript transcript;
    transcript.Append({agent::WorkingDirectory{"C:\\vcs\\appka"},
                       agent::AssistantText{text}});
    return transcript.blocks().back().body;
  };
  CHECK_EQ(answer("Je v [window.h](/C:/vcs/appka/src/win/window.h) a "
                  "[main.cpp](/C:/vcs/appka/src/main.cpp)."),
           std::wstring(L"Je v src/win/window.h a src/main.cpp."));
  // Riadok ako "#L" sa prepise na ":", popis s riadkom je stale chvost.
  CHECK_EQ(answer("[window.h:42](/C:/vcs/appka/src/win/window.h#L42)"),
           std::wstring(L"src/win/window.h:42"));
  CHECK_EQ(answer("[x.cpp](C:\\vcs\\appka\\src\\x.cpp#L3C5)"),
           std::wstring(L"src\\x.cpp:3:5"));
  // Popis, ktory nie je chvostom cesty, zostane -- je to slovo modelu.
  CHECK_EQ(answer("pozri [tu](/C:/vcs/appka/docs/a.md)"),
           std::wstring(L"pozri tu (docs/a.md)"));
  // Mimo projektu a obycajny odkaz zostanu, ako prisli.
  const std::string outside =
      "[a.txt](/C:/ine/a.txt) [web](https://example.com) [b](/C:/vcs/appka2/b)";
  CHECK_EQ(answer(outside), model::Utf16FromUtf8(outside));
}

// Pokyn, ktory adapter posle modelu pri zamietnuti, vrati CLI v streame ako
// text vysledku nastroja -- a prepis by citatelovi ukazal anglicku vetu pre
// model.  Tvar zaznamu je odmerany sondou (CLI 2.1.288, 6. 10. 2026,
// claude-gui-lkk.52): obycajny retazec, is_error true, bez obalu a bez
// system/permission_denied.  Iny text chyby zostava, ako prisiel.
void TestOwnInstructionsStayOutOfTranscript() {
  TEST("transcript: vlastny pokyn modelu sa citatelovi neukaze");
  const auto result = [](const std::string& id, const std::string& text) {
    proto::Json block = {{"type", "tool_result"},
                         {"content", text},
                         {"is_error", true},
                         {"tool_use_id", id}};
    proto::Json record = {{"type", "user"}};
    record["message"] = {{"role", "user"},
                         {"content", proto::Json::array({block})}};
    return record;
  };
  model::Transcript transcript;
  transcript.Append(proto::TranslateRecord(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_B", "name": "Bash",
       "input": {"command": "echo hello > hello.txt"}},
      {"type": "tool_use", "id": "toolu_Q", "name": "AskUserQuestion",
       "input": {"questions": []}},
      {"type": "tool_use", "id": "toolu_X", "name": "Bash",
       "input": {"command": "ls"}}
    ]}
  })")));
  transcript.Append(
      proto::TranslateRecord(result("toolu_B", proto::kDeniedInstruction)));
  transcript.Append(proto::TranslateRecord(
      result("toolu_Q", proto::kQuestionDeclinedInstruction)));
  transcript.Append(proto::TranslateRecord(
      result("toolu_X", "Permission to use Bash has been denied.")));
  std::vector<std::wstring> results;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolResult) {
      results.push_back(block.summary);
    }
  }
  CHECK_EQ(results.size(), size_t{3});
  if (results.size() == 3) {
    CHECK_EQ(results[0], std::wstring(L"chyba: zamietnuté"));
    CHECK_EQ(results[1], std::wstring(L"chyba: bez odpovede"));
    CHECK(results[2].find(L"denied") != std::wstring::npos);
  }
}

// Schvalenie planu (claude-gui-lkk.43).  Sonda tools/probe_plan_exit.py na CLI
// 2.1.294: cesta auto -> default -> acceptEdits -> plan sa po schvaleni vrati
// do acceptEdits, lebo CLI si pamata rezim tesne pred planom -- nie ten, z
// ktoreho citatel vysiel.  setMode poslany so schvalenim nad tym vyhra.
void TestPlanApproval() {
  TEST("plan: rezim po schvaleni a plan vrateny");

  // Rezim pred planom ide po slove CLI, vratane prechodov cez Shift+Tab.
  proto::PermissionModeTracker tracker;
  tracker.Seed("auto");
  tracker.Observe(ModeStatus("default"));
  tracker.Observe(ModeStatus("acceptEdits"));
  tracker.Observe(ModeStatus("plan"));
  CHECK_EQ(tracker.beforePlan(), std::string("acceptEdits"));
  // Ozvena toho isteho rezimu ho neprepise na plan.
  tracker.Observe(ModeStatus("plan"));
  CHECK_EQ(tracker.beforePlan(), std::string("acceptEdits"));
  // Session zacata v plane nema odkial; CLI potom ide do default.
  proto::PermissionModeTracker started;
  started.Seed("plan");
  CHECK_EQ(started.beforePlan(), std::string());

  std::string chosen;
  std::vector<std::string> modes = proto::PlanModesAfter({}, "acceptEdits",
                                                         &chosen);
  CHECK_EQ(modes.size(), size_t{3});
  if (modes.size() == 3) {
    CHECK_EQ(modes[0], std::string("auto"));
    CHECK_EQ(modes[1], std::string("acceptEdits"));
    CHECK_EQ(modes[2], std::string("default"));
  }
  CHECK_EQ(chosen, std::string("acceptEdits"));
  CHECK_EQ((proto::PlanModesAfter({}, "", &chosen), chosen),
           std::string("default"));
  CHECK_EQ((proto::PlanModesAfter({}, "manual", &chosen), chosen),
           std::string("default"));
  // Odmietnuty auto sa neponuka, a ked bol pred planom, CLI ide do default.
  modes = proto::PlanModesAfter({"auto"}, "auto", &chosen);
  CHECK_EQ(modes.size(), size_t{2});
  CHECK_EQ(chosen, std::string("default"));
  // Rezim mimo troch sa prida na zaciatok, nech sa da zostat v nom.
  modes = proto::PlanModesAfter({}, "dontAsk", &chosen);
  CHECK_EQ(modes.size(), size_t{4});
  if (!modes.empty()) CHECK_EQ(modes[0], std::string("dontAsk"));
  CHECK_EQ(chosen, std::string("dontAsk"));

  // Pokyn pre model sa v prepise nahradi, slova citatela zostanu.
  const auto result = [](const std::string& id, const std::string& text) {
    proto::Json block = {{"type", "tool_result"},
                         {"content", text},
                         {"is_error", true},
                         {"tool_use_id", id}};
    proto::Json record = {{"type", "user"}};
    record["message"] = {{"role", "user"},
                         {"content", proto::Json::array({block})}};
    return record;
  };
  // Deny s interrupt: CLI da do vysledku vlastnu vetu (tools/probe_plan_revise.py,
  // CLI 2.1.294) a ta sa pri plane zmeni na "plan vrateny".  Pri inom nastroji
  // zostane -- v historii terminaloveho rozhovoru znamena obycajne zamietnutie.
  const std::string cli =
      "The user doesn't want to proceed with this tool use. The tool use was "
      "rejected (eg. if it was a file edit, the new_string was NOT written to "
      "the file). STOP what you are doing and wait for the user to tell you "
      "how to proceed.";
  model::Transcript transcript;
  proto::Translator translator;
  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_P", "name": "ExitPlanMode",
       "input": {"plan": "1. subor"}},
      {"type": "tool_use", "id": "toolu_R", "name": "ExitPlanMode",
       "input": {"plan": "2. subor"}},
      {"type": "tool_use", "id": "toolu_B", "name": "Bash",
       "input": {"command": "ls"}}
    ]}
  })")));
  transcript.Append(translator.Translate(result("toolu_P", cli)));
  // Session spred claude-gui-lkk.67: nas pokyn so slovami citatela za nim.
  transcript.Append(translator.Translate(result(
      "toolu_R", std::string(proto::kKeepPlanningInstruction) +
                     " Revise the plan and present it again. What the user "
                     "wants changed:\nbez testov\ndva")));
  transcript.Append(translator.Translate(result("toolu_B", cli)));
  std::vector<const model::Block*> results;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolResult) results.push_back(&block);
  }
  CHECK_EQ(results.size(), size_t{3});
  if (results.size() == 3) {
    CHECK_EQ(results[0]->body, std::wstring(L"plán vrátený na prepracovanie"));
    CHECK_EQ(results[1]->body,
             std::wstring(L"plán vrátený na prepracovanie\nbez testov\ndva"));
    CHECK(results[1]->body.find(L"Revise") == std::wstring::npos);
    CHECK(results[2]->body.find(L"doesn't want to proceed") !=
          std::wstring::npos);
  }
}

void TestEditAndWriteSayWhatChanged() {
  TEST("transcript: Edit a Write hovoria zmenu, nie vypis poli");
  model::Transcript transcript;
  proto::Json calls = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_E", "name": "Edit",
       "input": {"file_path": "src/x.cpp", "replace_all": false,
                 "old_string": "stary", "new_string": "novy\nriadok"}},
      {"type": "tool_use", "id": "toolu_W", "name": "Write",
       "input": {"file_path": "src/y.cpp", "content": "a\nb\nc"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(calls));
  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{2});

  // Zhrnutie povie velkost zmeny, aby sa kvoli nej nemuselo rozbalovat.
  CHECK_EQ(blocks[0].summary,
           std::wstring(L"Edit: src/x.cpp, 1 riadok na 2 riadky"));
  CHECK_EQ(blocks[1].summary, std::wstring(L"Write: src/y.cpp, 3 riadky"));

  // Telo je zmena, nie dump JSON poli.
  // Cesta je v nom cela -- dialog povolenia zhrnutie nema a bez nej by sa
  // pytal na zapis bez toho, aby povedal kam.
  CHECK_EQ(blocks[0].body,
           std::wstring(L"súbor: src/x.cpp\npôvodné:\nstary\nnové:\nnovy\n"
                        L"riadok"));
  CHECK(blocks[0].body.find(L"old_string") == std::wstring::npos);
  CHECK_EQ(blocks[1].body, std::wstring(L"súbor: src/y.cpp\nobsah:\na\nb\nc"));

  // Uspesny vysledok je jedno slovo, ktore nezopakuje cestu, a nie je co
  // rozbalovat -- povodna veta CLI bola dlhsia nez kInlineResultLimit, takze
  // sa zbalila do "vystup (1 riadok)".
  proto::Json results = proto::Json::parse(R"J({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_E",
       "content": "The file src/x.cpp has been updated successfully. (file state is current in your context - no need to Read it back)"},
      {"type": "tool_result", "tool_use_id": "toolu_W",
       "content": "File created successfully at: src/y.cpp"}
    ]}
  })J");
  transcript.Append(proto::TranslateRecord(results));
  CHECK_EQ(blocks.size(), size_t{4});
  CHECK_EQ(blocks[1].summary, std::wstring(L"zapísané"));
  CHECK_EQ(blocks[1].body, std::wstring(L"zapísané"));
  CHECK(!blocks[1].collapsible);
  CHECK_EQ(blocks[3].summary, std::wstring(L"vytvorené"));
  CHECK_EQ(blocks[3].toolName, std::wstring(L"Write"));

  // Ten isty prepis po anglicky: skladanie viet aj mnozne cislo idu cez
  // katalog, nie cez slovenske lepenie.
  i18n::SetLanguage(i18n::Lang::kEnglish);
  model::Transcript english;
  english.Append(proto::TranslateRecord(calls));
  english.Append(proto::TranslateRecord(results));
  const std::vector<model::Block>& en = english.blocks();
  CHECK_EQ(en[0].summary, std::wstring(L"Edit: src/x.cpp, 1 line to 2 lines"));
  CHECK_EQ(en[0].body, std::wstring(L"file: src/x.cpp\nbefore:\nstary\nafter:\n"
                                    L"novy\nriadok"));
  CHECK_EQ(en[2].body, std::wstring(L"file: src/y.cpp\ncontent:\na\nb\nc"));
  CHECK_EQ(en[1].summary, std::wstring(L"written"));
  CHECK_EQ(en[3].summary, std::wstring(L"created"));
  i18n::SetLanguage(i18n::Lang::kSlovak);

  // Bash sa nemeni: prikaz JE svojimi argumentmi a vystup je cely obsah.
  model::Transcript other;
  proto::Json bash = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_B", "name": "Bash",
       "input": {"command": "echo ahoj"}}
    ]}
  })");
  other.Append(proto::TranslateRecord(bash));
  CHECK_EQ(other.blocks()[0].summary, std::wstring(L"Bash: echo ahoj"));
  CHECK_EQ(other.blocks()[0].body, std::wstring(L"command: echo ahoj"));
}

// Dialog povolenia ukazuje volanie skor, nez sa spusti, prepis ho drzi potom.
// Ked by to boli dva rozne texty, citatel povoli jedno a precita si druhe --
// preto to obe strany beru z RenderToolCall a preto to kontroluje test.
void TestPermissionTextMatchesTranscript() {
  TEST("povolenie: dialog ukazuje ten isty text ako prepis");
  const std::string command =
      "git commit -m \"prva veta\n\ndruhy odstavec\"";
  proto::Json input = proto::Json::object();
  input["command"] = command;
  input["description"] = "Run the requested git commit command";

  // To iste volanie, raz ako blok prepisu.
  proto::Json call = proto::Json::object();
  call["type"] = "assistant";
  call["message"]["content"] = proto::Json::array();
  proto::Json use = proto::Json::object();
  use["type"] = "tool_use";
  use["id"] = "toolu_C";
  use["name"] = "Bash";
  use["input"] = input;
  call["message"]["content"].push_back(use);

  model::Transcript transcript;
  transcript.Append(proto::TranslateRecord(call));
  CHECK_EQ(transcript.blocks().size(), size_t{1});
  // Volanie tak, ako ho dostane dialog: zo ziadosti o povolenie, nie z bloku.
  const agent::ToolCall asked =
      proto::ToolCallFromInput("Bash", "toolu_C", input);
  CHECK_EQ(model::RenderToolCall(asked), transcript.blocks()[0].body);

  // A hlavne: zlomy riadkov su zlomy riadkov.  MessageBox pred tymto krokom
  // ukazoval input.dump(2), kde je viacriadkova commit sprava jeden riadok
  // s "\n" v nom -- nahlas "spatna lomka en" a po riadkoch sa neda prejst.
  const std::wstring shown = model::RenderToolCall(asked);
  CHECK(shown.find(L"command: git commit") != std::wstring::npos);
  CHECK(shown.find(L"prva veta\n\ndruhy odstavec") != std::wstring::npos);
  CHECK(shown.find(L"\\n") == std::wstring::npos);
  CHECK(shown.find(L'\r') == std::wstring::npos);
}

// Nastroje bez vlastneho tvaru (MCP, ToolSearch) ukazovali v prepise surovy
// JSON -- zatvorky, uvodzovky a "\n" citane po jednom (claude-gui-lkk.69).
// Tvary su z korpusu, nie z dokumentacie.
void TestShapelessToolsReadAsText() {
  TEST("transcript: nastroj bez vlastneho tvaru sa cita ako text, nie JSON");
  model::Transcript transcript;
  proto::Translator translator;
  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_S", "name": "ToolSearch",
       "input": {"max_results": 1, "query": "select:ExitPlanMode"}},
      {"type": "tool_use", "id": "toolu_M", "name": "mcp__screenreader__run_sequence",
       "input": {"gap_ms": 200, "steps": [
         {"kind": "press", "gestures": ["nvda+end", "enter"]},
         {"kind": "delay"}]}},
      {"type": "tool_use", "id": "toolu_N", "name": "mcp__screenreader__status",
       "input": {}},
      {"type": "tool_use", "id": "toolu_B", "name": "Bash",
       "input": {"command": "gh repo view --json name"}}
    ]}
  })")));
  const auto& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{4});
  CHECK_EQ(blocks[0].summary, std::wstring(L"ToolSearch: select:ExitPlanMode"));
  CHECK_EQ(blocks[1].summary,
           std::wstring(L"mcp__screenreader__run_sequence: gap_ms: 200; "
                        L"steps: 1. kind: press gestures: nvda+end, enter "
                        L"2. kind: delay"));
  // Kluce v poradi, v akom prisli, nie abecedne: "kind" je meno polozky
  // a patri pred jej podrobnosti (claude-gui-lkk.78).
  CHECK_EQ(blocks[1].body,
           std::wstring(L"gap_ms: 200\nsteps:\n  1.\n"
                        L"    kind: press\n    gestures: nvda+end, enter\n"
                        L"  2.\n    kind: delay"));
  // Bez argumentov len meno, nie "status: {}".
  CHECK_EQ(blocks[2].summary, std::wstring(L"mcp__screenreader__status"));

  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_S", "content": [
        {"type": "tool_reference", "tool_name": "ExitPlanMode"}]},
      {"type": "tool_result", "tool_use_id": "toolu_N",
       "content": "{\"state\":\"disconnected\",\"readers\":[\"nvda\",\"orca\"]}"},
      {"type": "tool_result", "tool_use_id": "toolu_B",
       "content": "{\"name\":\"agentaloud\"}"}
    ]}
  })")));
  auto bodyOf = [&](const char* id) {
    for (const model::Block& block : transcript.blocks()) {
      if (block.kind == model::BlockKind::ToolResult && block.toolUseId == id) {
        return block.body;
      }
    }
    return std::wstring(L"<none>");
  };
  CHECK_EQ(bodyOf("toolu_S"), std::wstring(L"ExitPlanMode"));
  CHECK_EQ(bodyOf("toolu_N"),
           std::wstring(L"state: disconnected\nreaders: nvda, orca"));
  // Vystup prikazu je pravda, aj ked je to JSON.
  CHECK_EQ(bodyOf("toolu_B"), std::wstring(L"{\"name\":\"agentaloud\"}"));
}

void TestFailedToolResultReadsLikeAnError() {
  TEST("transcript: neuspesny nastroj povie, co sa pokazilo");
  model::Transcript transcript;
  proto::Json call = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_E", "name": "Edit",
       "input": {"file_path": "src/x.cpp", "old_string": "a", "new_string": "b"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(call));

  proto::Json failed = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_E", "is_error": true,
       "content": "<tool_use_error>String to replace not found in file.\nString: a\nb</tool_use_error>"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(failed));
  const model::Block& result = transcript.blocks()[1];
  CHECK(result.isError);
  // Chybny vysledok NEDOSTANE slovo "zapisane" -- ten nastroj nezapisal nic.
  CHECK(result.summary.rfind(L"chyba: ", 0) == 0);
  CHECK(result.summary.find(L"String to replace not found in file.") !=
        std::wstring::npos);
  // Protokolovy obal do prepisu nepatri, ani do zhrnutia, ani do tela.
  CHECK(result.summary.find(L"tool_use_error") == std::wstring::npos);
  CHECK(result.body.find(L"tool_use_error") == std::wstring::npos);
  CHECK_EQ(result.body.substr(0, 6), std::wstring(L"String"));

  // Obal sam o sebe staci: keby stream pole is_error nikdy neposlal, blok je
  // stale chyba a klavesa e ho najde.
  proto::Json noField = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_X",
       "content": "<tool_use_error>File has not been read yet.</tool_use_error>"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(noField));
  const model::Block& second = transcript.blocks().back();
  CHECK(second.isError);
  CHECK_EQ(second.summary, std::wstring(L"chyba: File has not been read yet."));
  // Slovo "chyba" musi byt aj na riadku prepisu, nielen v reci: jednoriadkova
  // chyba je nezbalitelna, a kym sa kreslilo len telo, znela pri citani po
  // riadkoch rovnako ako uspesny vystup (claude-gui-lzv).
  const size_t last = transcript.blocks().size() - 1;
  CHECK_EQ(transcript.FirstLine(last),
           std::wstring(L"chyba: File has not been read yet."));

  // Uspesny jednoriadkovy vystup slovo nedostane -- bolo by pri kazdom prikaze.
  agent::ToolResult fine;
  fine.callId = "toolu_ok";
  fine.text = "hello";
  transcript.Append({agent::ToolCallFinished{fine}});
  CHECK_EQ(transcript.FirstLine(transcript.blocks().size() - 1),
           std::wstring(L"hello"));

  // Prazdna chyba nie je prazdny riadok.
  agent::ToolResult blank;
  blank.callId = "toolu_blank";
  blank.isError = true;
  transcript.Append({agent::ToolCallFinished{blank}});
  CHECK_EQ(transcript.FirstLine(transcript.blocks().size() - 1),
           std::wstring(L"chyba (prázdna)"));
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
}

void TestEmptyBlocksAreDropped() {
  TEST("transcript: prazdny text a thinking nerobia blok");
  // Videne v prvom behu GUI: prisiel blok "premýšľanie (0 riadkov)".
  model::Transcript transcript;
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "thinking", "thinking": ""},
      {"type": "text", "text": ""},
      {"type": "text", "text": "toto zostava"}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  CHECK_EQ(transcript.blocks().size(), size_t{1});

  // Prazdny vysledok nastroja je naopak odpoved a zostava.
  proto::Json result = proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_1", "content": ""}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(result));
  CHECK_EQ(transcript.blocks().size(), size_t{2});

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
}

void TestSpeakerPrefix() {
  TEST("transcript: obsahove bloky maju prefix hovoriaceho");
  // Bez neho splyva prompt s odpovedou do jedneho prudu riadkov a citajuci
  // nema z coho poznat, kde jeden koncil.  Prefix je len vo vykresleni --
  // body zostava cisty, lebo z neho cita rec.
  model::Transcript transcript;
  // Meno dava backend (Capabilities::agentName), model ho sam nevie.
  CHECK(transcript.SetAgentName(L"claude"));
  transcript.AppendUserPrompt(L"otazka");
  // Po prvom bloku uz nie: prefix je v texte a mapa rozsahov by nesedela.
  CHECK(!transcript.SetAgentName(L"codex"));
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "text", "text": "odpoved"},
      {"type": "tool_use", "id": "toolu_1", "name": "Read",
       "input": {"file_path": "a.txt"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));

  CHECK_EQ(transcript.Text().substr(0, 4), std::wstring(L"ja: "));
  CHECK_EQ(transcript.blocks()[0].body, std::wstring(L"otazka"));

  const model::Block& answer = transcript.blocks()[1];
  CHECK_EQ(transcript.Text().substr(answer.start, 8),
           std::wstring(L"claude: "));
  CHECK_EQ(answer.body, std::wstring(L"odpoved"));

  // Mechanika sa hlasi svojou hlavickou, prefix by bol druhy popis toho isteho.
  const model::Block& tool = transcript.blocks()[2];
  CHECK_EQ(transcript.Text().substr(tool.start, 5), std::wstring(L"Read:"));

  // A mapa rozsahov musi sediet aj po zbaleni obsahoveho bloku -- prefix je
  // v oboch tvaroch, takze rozdiel dlzok je len rozdiel tela a zhrnutia.
  std::string problem;
  transcript.SetCollapsed(1, true);
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.Text().substr(transcript.blocks()[1].start, 8),
           std::wstring(L"claude: "));
  transcript.SetCollapsed(0, true);
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.Text().substr(0, 4), std::wstring(L"ja: "));

  // Codex sa v prepise aj v reci vola svojim menom, nie "claude".
  model::Transcript codex;
  CHECK(codex.SetAgentName(L"codex"));
  codex.Append({agent::AssistantText{"ahoj"}});
  CHECK_EQ(codex.Text(), std::wstring(L"codex: ahoj\n"));
  CHECK_EQ(codex.SpeakerPrefix(codex.blocks()[0]), std::wstring(L"codex: "));
}

void TestHeadingMarks() {
  TEST("transcript: prompt a odpoved su nadpisy markdownu");
  // "# " pred hovoriacim, aby sa po nich dalo skakat navigaciou citaca
  // v markdowne.  Len prompt a odpoved, nie mechanika; aj v ulozenom subore.
  model::Transcript transcript;
  CHECK(transcript.SetAgentName(L"codex"));
  CHECK(transcript.SetHeadingMarks(true));
  transcript.AppendUserPrompt(L"otazka");
  CHECK(!transcript.SetHeadingMarks(false));
  transcript.Append({agent::AssistantText{"odpoved"}});
  agent::ToolCall call;
  call.id = "call_1";
  call.name = "Read";
  call.primary = "a.txt";
  transcript.Append({agent::ToolCallStarted{call}});
  CHECK_EQ(transcript.Text().substr(0, 6), std::wstring(L"# ja: "));
  const model::Block& answer = transcript.blocks()[1];
  CHECK_EQ(transcript.Text().substr(answer.start, 9),
           std::wstring(L"# codex: "));
  const model::Block& tool = transcript.blocks()[2];
  CHECK(transcript.Text().substr(tool.start, 2) != std::wstring(L"# "));
  // Rec hovori, kto hovori; znak nadpisu je vec zobrazenia.
  CHECK_EQ(transcript.SpeakerPrefix(answer), std::wstring(L"codex: "));
  CHECK(transcript.FullText().find(L"# ja: otazka\n\n# codex: odpoved\n") ==
        0);
  // Zalozka ulozena bez znaku (alebo s nim) sedi aj po prepnuti nastavenia.
  CHECK_EQ(model::LineFingerprint(L"# ja: otazka"),
           model::LineFingerprint(L"ja: otazka"));
  CHECK(model::LineFingerprint(L"ja: otazka") !=
        model::LineFingerprint(L"ja: ina"));
  std::string problem;
  transcript.SetCollapsed(1, true);
  CHECK(transcript.CheckInvariants(&problem));
}

void TestSubagentSpeaker() {
  TEST("transcript: bloky subagenta nesu jeho meno, aj nastroje");
  // Tvar z tools/probe_subagents.notes.md: volanie Agent v hlavnom zazname,
  // zaznamy subagenta s parent_tool_use_id, vysledok bez neho.
  proto::Translator translator;
  model::Transcript transcript;
  CHECK(transcript.SetAgentName(L"claude"));
  auto feed = [&](const char* line) {
    transcript.Append(translator.Translate(proto::Json::parse(line)));
  };
  feed(R"({"type":"assistant","parent_tool_use_id":null,"message":{"content":[
      {"type":"tool_use","id":"ag1","name":"Agent","input":{
       "description":"Prehladaj testy","subagent_type":"Explore",
       "prompt":"..."}},
      {"type":"tool_use","id":"ag2","name":"Agent","input":{
       "description":"Prehladaj model","subagent_type":"Explore",
       "prompt":"..."}},
      {"type":"tool_use","id":"ag3","name":"Agent","input":{
       "description":"Bez typu","prompt":"..."}}]}})");
  CHECK_EQ(transcript.blocks().size(), size_t{3});
  if (transcript.blocks().size() == 3) {
    // Volanie Agent je hlavneho agenta a v zhrnuti nesie meno subagenta --
    // jedine miesto, ktore povie, na co "Explore 2" poslali.
    CHECK(transcript.blocks()[0].speaker.empty());
    CHECK(transcript.blocks()[0].summary.find(L"Explore 1: Prehladaj testy") !=
          std::wstring::npos);
    CHECK(transcript.blocks()[1].summary.find(L"Explore 2: ") !=
          std::wstring::npos);
    CHECK(transcript.blocks()[2].summary.find(L"general-purpose 1: ") !=
          std::wstring::npos);
  }

  feed(R"({"type":"assistant","parent_tool_use_id":"ag2","message":{"content":[
      {"type":"text","text":"hladam"},
      {"type":"tool_use","id":"b1","name":"Bash","input":{"command":"ls"}}]}})");
  feed(R"({"type":"user","parent_tool_use_id":"ag2","message":{"content":[
      {"type":"tool_result","tool_use_id":"b1","content":"a\nb\nc"}]}})");
  // Subagent, ktoreho volanie sme nevideli (spusteny pred obnovenim).
  feed(R"({"type":"assistant","parent_tool_use_id":"cudzi","message":{
      "content":[{"type":"text","text":"neznamy"}]}})");
  // Hand-back: vysledok volania Agent, bez parent_tool_use_id.
  feed(R"({"type":"user","message":{"content":[
      {"type":"tool_result","tool_use_id":"ag2","content":"hotovo"}]}})");

  const auto& blocks = transcript.blocks();
  auto find = [&](model::BlockKind kind, const std::string& id) {
    for (const model::Block& block : blocks) {
      if (block.kind == kind && block.toolUseId == id) return &block;
    }
    return static_cast<const model::Block*>(nullptr);
  };
  const model::Block* bash = find(model::BlockKind::ToolUse, "b1");
  const model::Block* output = find(model::BlockKind::ToolResult, "b1");
  const model::Block* handBack = find(model::BlockKind::ToolResult, "ag2");
  CHECK(bash != nullptr && bash->speaker == L"Explore 2");
  CHECK(output != nullptr && output->speaker == L"Explore 2");
  CHECK(handBack != nullptr && handBack->speaker.empty());
  // Mechanicky blok subagenta ma predponu aj zbaleny, aj rozbaleny.
  if (bash != nullptr) {
    CHECK_EQ(transcript.Text().substr(bash->start, 16),
             std::wstring(L"Explore 2: Bash:"));
    const size_t index = static_cast<size_t>(bash - blocks.data());
    transcript.SetCollapsed(index, false);
    CHECK_EQ(transcript.Text().substr(transcript.blocks()[index].start, 11),
             std::wstring(L"Explore 2: "));
  }
  bool said = false, stranger = false;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind != model::BlockKind::AssistantText) continue;
    const std::wstring line = transcript.Text().substr(block.start, block.length);
    if (line == L"Explore 2: hladam\n") said = true;
    if (line == L"general-purpose 2: neznamy\n") stranger = true;
  }
  CHECK(said);
  CHECK(stranger);
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
}

void TestSubagentNumberingAfterResume() {
  TEST("translate: po obnoveni sa subagenti cisluju dalej, nie od 1");
  // Historia uz ma dvoch Explore; prvy novy po --resume je Explore 3
  // (claude-gui-b8n.8).
  std::vector<proto::Json> records = {proto::Json::parse(
      R"({"type":"assistant","message":{"content":[
      {"type":"tool_use","id":"h1","name":"Agent","input":{
       "description":"a","subagent_type":"Explore","prompt":"..."}},
      {"type":"tool_use","id":"h2","name":"Agent","input":{
       "description":"b","subagent_type":"Explore","prompt":"..."}}]}})")};
  proto::Translator live;
  proto::TranslateHistory(records, &live);
  model::Transcript transcript;
  CHECK(transcript.SetAgentName(L"claude"));
  transcript.Append(live.Translate(proto::Json::parse(
      R"({"type":"assistant","message":{"content":[
      {"type":"tool_use","id":"n1","name":"Agent","input":{
       "description":"c","subagent_type":"Explore","prompt":"..."}},
      {"type":"tool_use","id":"n2","name":"Agent","input":{
       "description":"d","subagent_type":"Plan","prompt":"..."}}]}})")));
  CHECK_EQ(transcript.blocks().size(), size_t{2});
  if (transcript.blocks().size() == 2) {
    CHECK(transcript.blocks()[0].summary.find(L"Explore 3: c") !=
          std::wstring::npos);
    CHECK(transcript.blocks()[1].summary.find(L"Plan 1: d") !=
          std::wstring::npos);
  }
}

void TestPermissionFromSubagentNamed() {
  TEST("translate: can_use_tool subagenta nesie jeho meno cez agent_id");
  // Tvar odpozorovany v tools/probe_subagents.py (2.1.293): can_use_tool
  // nema parent_tool_use_id, len agent_id, ten isty ako zaznamy subagenta
  // (claude-gui-b8n.10).
  proto::Translator translator;
  translator.Translate(proto::Json::parse(
      R"({"type":"assistant","message":{"content":[
      {"type":"tool_use","id":"call1","name":"Agent","input":{
       "description":"a","subagent_type":"Explore","prompt":"..."}}]}})"));
  translator.Translate(proto::Json::parse(
      R"({"type":"assistant","message":{"content":[
      {"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls"}}]},
      "parent_tool_use_id":"call1","agent_id":"a6ea9"})"));
  proto::PermissionRequest request;
  CHECK(proto::ParsePermissionRequest(
      proto::Json::parse(R"({"type":"control_request","request_id":"r1",
      "request":{"subtype":"can_use_tool","tool_name":"Bash",
      "input":{"command":"ls"},"tool_use_id":"t1","agent_id":"a6ea9"}})"),
      &request));
  CHECK_EQ(request.agentId, std::string("a6ea9"));
  CHECK_EQ(translator.AgentName(request.agentId), std::string("Explore 1"));
  CHECK(translator.AgentName("").empty());
  CHECK_EQ(translator.AgentName("nezname"), std::string("agent"));
}

void TestSummariesAreOneLine() {
  TEST("transcript: zhrnutie je vzdy jeden riadok");
  model::Transcript transcript;
  proto::Json assistant = proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_1", "name": "Bash",
       "input": {"command": "prvy riadok\ndruhy riadok\ntreti"}}
    ]}
  })");
  transcript.Append(proto::TranslateRecord(assistant));
  for (const model::Block& block : transcript.blocks()) {
    CHECK(block.summary.find(L'\n') == std::wstring::npos);
  }
}

// -------------------------------------------------------------- 2. fixtury

void TestAskUserQuestionRoundTrip() {
  TEST("ask: otazka s moznostami je can_use_tool a odpoved ide v updatedInput");
  // Zaznam je odpozorovany naostro cez tools/probe_ask.py (2026-09-05), nie
  // vymysleny -- a prave to je na nom to podstatne. Navrh (claude-gui-lkk.15)
  // predpokladal subtyp 'request_user_dialog'; v skutocnosti pride obycajny
  // 'can_use_tool' pre nastroj AskUserQuestion, s 'requires_user_interaction'.
  proto::Json record = proto::Json::parse(R"J({
    "type": "control_request",
    "request_id": "574ca6a9-5914-4049-90c0-3dab76a80dcc",
    "request": {
      "subtype": "can_use_tool",
      "tool_name": "AskUserQuestion",
      "display_name": "AskUserQuestion",
      "input": {
        "questions": [
          {
            "question": "Čo piješ radšej?",
            "header": "Nápoj",
            "options": [
              {"label": "Čaj", "description": "Horúci čaj."},
              {"label": "Káva", "description": "Espresso alebo filtrovaná."},
              {"label": "Voda", "description": "Obyčajná alebo perlivá."}
            ],
            "multiSelect": false
          }
        ]
      },
      "tool_use_id": "toolu_01BtCsVpXnUEpU3vD2DbphcQ",
      "requires_user_interaction": true
    }
  })J");

  proto::PermissionRequest request;
  CHECK(proto::ParsePermissionRequest(record, &request));
  CHECK_EQ(request.toolName, std::string("AskUserQuestion"));
  CHECK(request.requiresUserInteraction);

  std::vector<proto::AskQuestion> questions;
  CHECK(proto::ParseAskUserQuestion(request.input, &questions));
  CHECK_EQ(questions.size(), size_t{1});
  CHECK_EQ(questions[0].question, std::string("Čo piješ radšej?"));
  CHECK_EQ(questions[0].header, std::string("Nápoj"));
  CHECK(!questions[0].multiSelect);
  CHECK_EQ(questions[0].options.size(), size_t{3});
  CHECK_EQ(questions[0].options[1].label, std::string("Káva"));
  CHECK_EQ(questions[0].options[2].description,
           std::string("Obyčajná alebo perlivá."));

  // Odpoved je klucovana TEXTOM OTAZKY, nie indexom ani hlavickou, a pre
  // jednovyberovu otazku je to retazec. Overene naostro: na tuto odpoved CLI
  // vratilo tool_result 'Your questions have been answered: ...="Čaj"'.
  const proto::Json updated = proto::MakeAskAnswers(
      request.input, questions, {{std::string("Čaj")}});
  CHECK_EQ(updated["answers"]["Čo piješ radšej?"].get<std::string>(),
           std::string("Čaj"));
  // updatedInput NAHRADZUJE argumenty nastroja, takze otazky v nom musia
  // zostat -- inak by sa volanie odoslalo bez toho, na co odpoveda.
  CHECK(updated.contains("questions"));
  CHECK_EQ(updated["questions"].size(), size_t{1});

  // Neoznacena otazka sa vynecha. Je to legalne: CLI vtedy povie modelu, nech
  // sa spyta znova. Dialog to nerobi -- Esc je zamietnutie celeho volania --
  // ale vrstva pod nim to musi zniest.
  const proto::Json none =
      proto::MakeAskAnswers(request.input, questions, {{}});
  CHECK(none["answers"].empty());

  // Viacnasobny vyber sa posiela ako pole, jednoduchy ako retazec. Rozdiel
  // nie je kozmeticky: validator CLI pole pri multiSelect=false neuzna a
  // vysledok potom znie inak.
  proto::Json multiInput = request.input;
  multiInput["questions"][0]["multiSelect"] = true;
  std::vector<proto::AskQuestion> multi;
  CHECK(proto::ParseAskUserQuestion(multiInput, &multi));
  CHECK(multi[0].multiSelect);
  const proto::Json both = proto::MakeAskAnswers(
      multiInput, multi, {{std::string("Čaj"), std::string("Voda")}});
  CHECK(both["answers"]["Čo piješ radšej?"].is_array());
  CHECK_EQ(both["answers"]["Čo piješ radšej?"].size(), size_t{2});

  // Co sa neda nakreslit, to sa neparsuje: otazka bez moznosti (kind "text"
  // a "number" su za prepinacom a na tomto streame sa nikdy neobjavili) by
  // znamenala dialog s prazdnym zoznamom. Vtedy je lepsi vseobecny prompt.
  std::vector<proto::AskQuestion> rejected;
  CHECK(!proto::ParseAskUserQuestion(
      proto::Json::parse(R"J({"questions": []})J"), &rejected));
  CHECK(!proto::ParseAskUserQuestion(
      proto::Json::parse(R"J({"questions": [{"question": "a?"}]})J"),
      &rejected));
  CHECK(!proto::ParseAskUserQuestion(proto::Json::parse(R"J({})J"), &rejected));

  // Bezny nastroj sa nezmenil: bez pola je priznak nepravdivy.
  proto::PermissionRequest bash;
  CHECK(proto::ParsePermissionRequest(
      proto::Json::parse(
          R"J({"type": "control_request", "request_id": "r1",
               "request": {"subtype": "can_use_tool", "tool_name": "Bash",
                           "input": {"command": "echo"}}})J"),
      &bash));
  CHECK(!bash.requiresUserInteraction);
}

void TestQuestionsReadAsText() {
  TEST("transcript: otazka s moznostami nie je v prepise dump JSON");
  model::Transcript transcript;
  proto::Json call = proto::Json::parse(R"J({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_Q", "name": "AskUserQuestion",
       "input": {"questions": [
         {"question": "Čo piješ radšej?", "header": "Nápoj",
          "multiSelect": false,
          "options": [{"label": "Čaj", "description": "Horúci."},
                      {"label": "Voda", "description": ""}]}
       ]}}
    ]}
  })J");
  transcript.Append(proto::TranslateRecord(call));
  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{1});

  // Zhrnutie je otazka, nie "{"questions":[{"question":...". Riadok, ktory
  // pocuje citatel pri prechode blokmi, musi povedat, na co sa islo pytat.
  CHECK_EQ(blocks[0].summary,
           std::wstring(L"AskUserQuestion: Čo piješ radšej?"));
  // Telo je otazka a jej moznosti pod nou -- prepis je jedine miesto, kde sa
  // da otazka precitat este raz, ked uz dialog nie je na obrazovke.
  CHECK_EQ(blocks[0].body,
           std::wstring(L"1. Čo piješ radšej?\n   Čaj — Horúci.\n   Voda"));
  CHECK(blocks[0].body.find(L"questions") == std::wstring::npos);
}

// Tvar z tools/probe_plan_revise.py (CLI 2.1.294, claude-gui-lkk.67): po
// vrateni planu nesie tool_use v zazname assistant STARY plan a can_use_tool
// novy, zo suboru planu.  Adapter posle ToolCallChanged so vstupom
// z can_use_tool a prepis blok prepise na mieste.
void TestPlanReadsAsTextAndFollowsPermission() {
  TEST("transcript: ExitPlanMode je text planu a prevezme plan z can_use_tool");
  model::Transcript transcript;
  proto::Json call = proto::Json::parse(R"J({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_P", "name": "ExitPlanMode",
       "input": {"plan": "# Plan: create bye.txt\n\n1. Write bye.txt",
                 "planFilePath": "C:\\plans\\p.md"}}
    ]}
  })J");
  transcript.Append(proto::TranslateRecord(call));
  transcript.AppendUserPrompt(L"dalsi blok za planom");
  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{2});
  CHECK(blocks[0].summary.find(L"ExitPlanMode: Plan: create bye.txt") == 0);
  CHECK_EQ(blocks[0].body,
           std::wstring(L"# Plan: create bye.txt\n\n1. Write bye.txt"));
  const size_t id = blocks[0].id;

  // Ten isty plan druhy raz: nic sa nemeni, ziadna uprava pre pohlad.
  const proto::Json same = proto::Json::parse(
      R"J({"plan": "# Plan: create bye.txt\n\n1. Write bye.txt",
           "planFilePath": "C:\\plans\\p.md"})J");
  CHECK(transcript
            .Append({agent::ToolCallChanged{
                proto::ToolCallFromInput("ExitPlanMode", "toolu_P", same)}})
            .empty());

  const proto::Json revised = proto::Json::parse(
      R"J({"plan": "# Plan: create farewell.txt\n\n1. Write farewell.txt",
           "planFilePath": "C:\\plans\\p.md"})J");
  const std::vector<model::Edit> edits = transcript.Append(
      {agent::ToolCallChanged{
          proto::ToolCallFromInput("ExitPlanMode", "toolu_P", revised)}});
  CHECK_EQ(edits.size(), size_t{1});
  CHECK_EQ(blocks.size(), size_t{2});
  CHECK_EQ(blocks[0].id, id);
  CHECK(blocks[0].summary.find(L"ExitPlanMode: Plan: create farewell.txt") ==
        0);
  CHECK(blocks[0].body.find(L"bye.txt") == std::wstring::npos);
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));

  // Volanie, ktore v prepise nie je, prepis nezmeni.
  CHECK(transcript
            .Append({agent::ToolCallChanged{
                proto::ToolCallFromInput("ExitPlanMode", "toolu_X", revised)}})
            .empty());
}

// Tvar zo skutocnej session (aa-plan-test-67, CLI 2.1.294, 2026-10-12):
// tool_use prepracovaneho planu nesie stary plan, schvaleny vysledok nesie
// novy v toolUseResult.plan.  Inde na disku novy plan nie je (lkk.68).
void TestResumedPlanReadsTheApprovedPlan() {
  TEST("history: ExitPlanMode po --resume ukazuje schvaleny plan");
  const std::vector<proto::Json> records = {
      proto::Json::parse(R"J({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_P", "name": "ExitPlanMode",
       "input": {"plan": "# Plan: create bye.txt\n\n1. Write bye.txt",
                 "planFilePath": "C:\\plans\\p.md"}}
    ]}
  })J"),
      proto::Json::parse(R"J({
    "type": "user",
    "message": {"role": "user", "content": [
      {"type": "tool_result", "tool_use_id": "toolu_P",
       "content": "User has approved your plan.\n\n## Approved Plan:\n# Plan: create farewell.txt"}
    ]},
    "toolUseResult": {"plan": "# Plan: create farewell.txt\n\n1. Write farewell.txt",
                      "isAgent": false, "filePath": "C:\\plans\\p.md"}
  })J")};
  model::Transcript transcript;
  model::RestoreHistory(proto::TranslateHistory(records, nullptr), &transcript);
  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{2});
  CHECK(blocks[0].summary.find(L"ExitPlanMode: Plan: create farewell.txt") ==
        0);
  CHECK(blocks[0].body.find(L"bye.txt") == std::wstring::npos);
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
}

// Text volania s danym id v prepise po --resume.
std::wstring PlanBodyAfterResume(const std::vector<proto::Json>& records,
                                 const std::string& callId) {
  model::Transcript transcript;
  model::RestoreHistory(proto::TranslateHistory(records, nullptr), &transcript);
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolUse && block.toolUseId == callId) {
      return block.body;
    }
  }
  return L"<volanie nie je v prepise>";
}

proto::Json PlanToolUse(const std::string& id, const std::string& name,
                        const std::string& input) {
  return proto::Json::parse(
      R"({"type": "assistant", "message": {"content": [{"type": "tool_use", "id": ")" +
      id + R"(", "name": ")" + name + R"(", "input": )" + input + "}]}}");
}

proto::Json PlanToolResult(const std::string& id, bool error,
                           const std::string& outcome) {
  return proto::Json::parse(
      R"({"type": "user", "message": {"role": "user", "content": [{"type": "tool_result", "tool_use_id": ")" +
      id + R"(", "is_error": )" + (error ? "true" : "false") +
      R"(, "content": "x"}]}, "toolUseResult": )" + outcome + "}");
}

// Poradie zo skutocnej session (probe_plan_revise.py, CLI 2.1.294): Write
// suboru planu, ExitPlanMode so STARYM planom, az potom vysledok Write a
// vrateny ExitPlanMode.  Ziadost o povolenie niesla obsah suboru (lkk.68).
void TestResumedReturnedPlanReadsThePlanFile() {
  TEST("history: vrateny prepracovany plan po --resume je obsah suboru planu");
  const std::string path = R"(C:\\plans\\mitten.md)";
  const std::string bye = R"("# Plan: create bye.txt\n\n1. Write bye.txt")";
  const std::string farewell =
      R"("# Plan: create farewell.txt\n\n1. Write farewell.txt")";
  const std::string exitBye =
      R"({"plan": )" + bye + R"(, "planFilePath": ")" + path + R"("})";
  const std::vector<proto::Json> records = {
      PlanToolUse("w1", "Write",
                  R"({"file_path": ")" + path + R"(", "content": )" + bye + "}"),
      PlanToolResult("w1", false,
                     R"({"type": "create", "filePath": ")" + path +
                         R"(", "content": )" + bye + "}"),
      PlanToolUse("e1", "ExitPlanMode", exitBye),
      PlanToolResult("e1", true,
                     R"("Error: Name the file farewell.txt instead.")"),
      PlanToolUse("w2", "Write",
                  R"({"file_path": ")" + path + R"(", "content": )" + farewell +
                      "}"),
      PlanToolUse("e2", "ExitPlanMode", exitBye),
      // Cesta inak napisana: ten isty subor.
      PlanToolResult("w2", false,
                     R"({"type": "update", "filePath": "c:/plans/MITTEN.md", "content": )" +
                         farewell + "}"),
      PlanToolResult("e2", true, R"("User rejected tool use")")};
  const std::wstring first = PlanBodyAfterResume(records, "e1");
  CHECK(first.find(L"bye.txt") != std::wstring::npos);
  const std::wstring second = PlanBodyAfterResume(records, "e2");
  CHECK(second.find(L"farewell.txt") != std::wstring::npos);
  CHECK(second.find(L"bye.txt") == std::wstring::npos);
}

// Edit nesie cely subor pred upravou (originalFile), takze netreba poznat
// predchadzajuci Write.  Tvar toolUseResult z probe_plan_rounds.py.
void TestResumedPlanFollowsAnEdit() {
  TEST("history: plan upraveny cez Edit po --resume, aj bez znameho Write");
  auto records = [](const std::string& oldString, bool all) {
    const std::string stale =
        R"({"plan": "# Plan\n\n1. qq\n2. qq", "planFilePath": "C:\\plans\\p.md"})";
    return std::vector<proto::Json>{
        PlanToolUse("e1", "ExitPlanMode", stale),
        PlanToolResult("e1", true, R"("User rejected tool use")"),
        PlanToolResult(
            "d1", false,
            R"({"filePath": "C:\\plans\\p.md", "oldString": ")" + oldString +
                R"(", "newString": "b", "originalFile": "# Plan\n\n1. qq\n2. qq", "replaceAll": )" +
                (all ? "true" : "false") + "}"),
        PlanToolUse("e2", "ExitPlanMode", stale),
        PlanToolResult("e2", true, R"("User rejected tool use")")};
  };
  CHECK_EQ(PlanBodyAfterResume(records("qq", false), "e2"),
           std::wstring(L"# Plan\n\n1. b\n2. qq"));
  CHECK_EQ(PlanBodyAfterResume(records("qq", true), "e2"),
           std::wstring(L"# Plan\n\n1. b\n2. b"));
  // Edit, ktory do suboru nesedi: radsej plan z tool_use nez vymysleny.
  CHECK_EQ(PlanBodyAfterResume(records("z", false), "e2"),
           std::wstring(L"# Plan\n\n1. qq\n2. qq"));
}

// Ktoru session vybere '-c'.  Su to testy prvej kategorie -- overuju MOJE
// pravidlo (najnovsia podla casu posledneho zaznamu, ktory cas nesie), nie
// format.  Zaznamy su preto minimalne, ale ich tvar vymysleny nie je: typy
// 'last-prompt' a 'atis-latch' bez pola 'timestamp' su odcitane zo skutocnych
// suborov v ~/.claude/projects (2026-09-06) a prave ony su dovod, preco sa
// nesmie triedit podla mtime.
void WriteFile(const std::filesystem::path& path, const std::string& text) {
  std::ofstream file(path, std::ios::binary);
  file << text;
}

void TestSessionPickIgnoresMtime() {
  TEST("sessions: najnovsia je podla casu zaznamu, nie podla mtime");
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / "agentaloud-sessions-test";
  std::error_code code;
  fs::remove_all(root, code);
  const std::wstring project = L"C:\\demo\\projekt";
  const fs::path directory =
      root / "projects" / proto::ProjectKey(project);
  fs::create_directories(directory, code);
  CHECK(!code);
  // Cez CLAUDE_CONFIG_DIR, lebo ho CLI pozna a appka podla neho hlada -- takze
  // tento test overuje aj to.
  _wputenv_s(L"CLAUDE_CONFIG_DIR", root.wstring().c_str());

  // Starsia session, ale zapisana ako druha, takze ma NOVSI mtime.  Presne to
  // sa stane, ked sa dva rozhovory zavru tesne po sebe.
  WriteFile(directory / "novsia.jsonl",
            "{\"type\":\"user\",\"timestamp\":\"2026-09-02T09:00:00.000Z\","
            "\"message\":{\"content\":\"aku farbu ma obloha\"}}\n"
            "{\"type\":\"last-prompt\",\"lastPrompt\":\"aku farbu\"}\n");
  WriteFile(directory / "starsia.jsonl",
            "{\"type\":\"user\",\"timestamp\":\"2026-09-01T10:00:00.000Z\","
            "\"message\":{\"content\":\"nieco davne\"}}\n"
            "{\"type\":\"atis-latch\",\"atis\":{}}\n");
  // Nastavene rukou, nie ponechane na poradie zapisu: keby sa oba casy zmestili
  // do jedneho tiku hodin, test by presiel aj s triedenim podla mtime, cize
  // presne v pripade, ktory ma chytit.
  const auto now = fs::last_write_time(directory / "starsia.jsonl");
  fs::last_write_time(directory / "novsia.jsonl", now - std::chrono::hours(48));
  CHECK(fs::last_write_time(directory / "starsia.jsonl") >
        fs::last_write_time(directory / "novsia.jsonl"));

  proto::SessionSummary latest;
  CHECK(proto::LatestSession(project, &latest));
  CHECK_EQ(latest.id, std::wstring(L"novsia"));
  CHECK_EQ(latest.firstPrompt, std::string("aku farbu ma obloha"));
  CHECK_EQ(latest.lastStamp, std::string("2026-09-02T09:00:00.000Z"));

  // Projekt bez adresara nie je chyba, len nema co obnovit.
  CHECK(!proto::LatestSession(L"C:\\demo\\prazdny", &latest));

  fs::remove_all(root, code);
  _wputenv_s(L"CLAUDE_CONFIG_DIR", L"");
}

void TestProjectConversations() {
  TEST("sessions: zoznam rozhovorov projektu, najnovsi hore");
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / "agentaloud-list-test";
  std::error_code code;
  fs::remove_all(root, code);
  const std::wstring project = L"C:\\demo\\zoznam";
  const fs::path directory = root / "projects" / proto::ProjectKey(project);
  fs::create_directories(directory, code);
  CHECK(!code);
  _wputenv_s(L"CLAUDE_CONFIG_DIR", root.wstring().c_str());

  // Projekt, v ktorom este nikto nebol, ma prazdny zoznam, nie chybu.
  std::vector<agent::Conversation> list;
  CHECK(proto::ProjectConversations(L"C:\\demo\\nikdy", &list));
  CHECK(list.empty());

  WriteFile(directory / "a.jsonl",
            "{\"type\":\"user\",\"timestamp\":\"2026-09-01T10:00:00.000Z\","
            "\"message\":{\"content\":\"prvy\\nrozhovor\"}}\n");
  WriteFile(directory / "b.jsonl",
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T10:00:00.000Z\","
            "\"message\":{\"content\":\"treti\"}}\n");
  WriteFile(directory / "c.jsonl",
            "{\"type\":\"user\",\"timestamp\":\"2026-09-02T10:00:00.000Z\","
            "\"message\":{\"content\":\"druhy\"}}\n");
  // Nie rozhovor: ani jeden zaznam user/assistant.  Do zoznamu nepatri.
  WriteFile(directory / "d.jsonl", "{\"type\":\"summary\"}\n");

  CHECK(proto::ProjectConversations(project, &list));
  CHECK_EQ(list.size(), size_t(3));
  if (list.size() == 3) {
    CHECK_EQ(list[0].id, std::wstring(L"b"));
    CHECK_EQ(list[1].id, std::wstring(L"c"));
    CHECK_EQ(list[2].id, std::wstring(L"a"));
    CHECK_EQ(list[2].firstPrompt, std::string("prvy rozhovor"));
    // 2026-09-03T10:00:00Z
    CHECK_EQ(list[0].lastActive, 1788429600LL);
  }
  CHECK_EQ(proto::UnixSeconds("neskoro"), 0LL);

  fs::remove_all(root, code);
  _wputenv_s(L"CLAUDE_CONFIG_DIR", L"");
}

void TestClaudeProjectFolders() {
  TEST("sessions: priecinky so zaznamom, cas najnovsieho rozhovoru");
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / "agentaloud-folders-test";
  std::error_code code;
  fs::remove_all(root, code);
  const fs::path projects = root / "projects";
  // Meno adresara schvalne nesedi s cwd: cesta sa z neho neda vratit, berie
  // sa zo zaznamov.
  const fs::path first = projects / "C--demo-prvy";
  const fs::path second = projects / "C--demo-Prie-inok";
  const fs::path silent = projects / "C--demo-ticho";
  fs::create_directories(first / "sub", code);
  fs::create_directories(second, code);
  fs::create_directories(silent, code);
  CHECK(!code);

  const auto at = [](int day) {
    return std::chrono::file_clock::from_sys(
        std::chrono::sys_days(std::chrono::year(2026) / 9 / day));
  };
  const auto user = [](const std::string& cwd, const std::string& stamp,
                       const std::string& text) {
    return "{\"type\":\"user\",\"cwd\":\"" + cwd + "\",\"timestamp\":\"" +
           stamp + "\",\"message\":{\"content\":\"" + text + "\"}}\n";
  };
  // Najnovsi mtime, ale stary rozhovor: zapisany neskor (zatvoreny, prepisany).
  WriteFile(first / "x.jsonl",
            user("C:\\\\demo\\\\PRVY", "2026-09-01T10:00:00.000Z", "stary") +
                "{\"type\":\"last-prompt\"}\n");
  fs::last_write_time(first / "x.jsonl", at(5));
  // Starsi mtime, ale novsi rozhovor -- predvyber podla mtime ho nesmie
  // preskocit, lebo jeho mtime je novsi nez cas z x.  Posledny zaznam je
  // vacsi nez prve okno citania od konca, takze sa okno musi zvacsit.
  WriteFile(first / "y.jsonl",
            user("C:\\\\demo\\\\prvy", "2026-09-02T10:00:00.000Z", "skor") +
                user("C:\\\\demo\\\\prvy", "2026-09-03T10:00:00.000Z",
                     std::string(200000, 'a')));
  fs::last_write_time(first / "y.jsonl", at(4));
  // Starsi nez cas z y: nesmie nic zmenit, ani keby sa precital.
  WriteFile(first / "z.jsonl",
            user("C:\\\\demo\\\\zly", "2026-08-01T10:00:00.000Z", "davno"));
  fs::last_write_time(first / "z.jsonl", at(1) - std::chrono::hours(24 * 20));
  // Rozhovory subagentov a vystupy nastrojov v podadresari sa neratu.
  WriteFile(first / "sub" / "w.jsonl",
            user("C:\\\\demo\\\\sub", "2026-09-09T10:00:00.000Z", "sub"));
  WriteFile(second / "a.jsonl",
            user("C:\\\\demo\\\\Prie\xC4\x8Dinok", "2026-09-02T08:00:00.000Z",
                 "ahoj"));
  // Ziadny zaznam user ani assistant: priecinok bez rozhovoru.
  WriteFile(silent / "b.jsonl", "{\"type\":\"summary\"}\n");

  std::vector<agent::Project> list;
  CHECK(proto::ProjectFolders(&list, root.wstring()));
  std::sort(list.begin(), list.end(),
            [](const agent::Project& a, const agent::Project& b) {
              return a.lastActive > b.lastActive;
            });
  CHECK_EQ(list.size(), size_t(2));
  if (list.size() == 2) {
    CHECK_EQ(list[0].path, std::wstring(L"C:\\demo\\prvy"));
    CHECK_EQ(list[0].lastActive, 1788429600LL);  // 2026-09-03T10:00:00Z
    CHECK_EQ(list[1].path, std::wstring(L"C:\\demo\\Prie\u010Dinok"));
  }

  // Domov bez projects/ nie je chyba, len nic.
  CHECK(proto::ProjectFolders(&list, (root / "nikde").wstring()));
  CHECK(list.empty());

  fs::remove_all(root, code);
}

void TestCodexThreadPage() {
  TEST("codex: stranka thread/list ako zoznam rozhovorov");
  // Tvar podla tools/probe_codex_list.notes.md, hodnoty vymyslene.
  const proto::Json page = proto::Json::parse(R"({
    "data": [
      {"id": "019a0000-0000-7000-8000-000000000001",
       "preview": "oprav\n  test\tprosim", "name": null,
       "createdAt": 1788000000, "updatedAt": 1788429600,
       "cwd": "C:\\demo", "status": {"type": "notLoaded"}},
      {"id": "", "preview": "bez id", "updatedAt": 1},
      {"id": "019a0000-0000-7000-8000-000000000002", "preview": "druhy"}
    ],
    "nextCursor": "dalsia", "backwardsCursor": null})");
  std::vector<agent::Conversation> list;
  CHECK_EQ(proto::codex::AppendThreadPage(page, &list),
           std::string("dalsia"));
  CHECK_EQ(list.size(), size_t(2));
  if (list.size() == 2) {
    CHECK_EQ(list[0].id,
             std::wstring(L"019a0000-0000-7000-8000-000000000001"));
    CHECK_EQ(list[0].firstPrompt, std::string("oprav test prosim"));
    CHECK_EQ(list[0].lastActive, 1788429600LL);
    CHECK_EQ(list[1].lastActive, 0LL);
  }
  // Posledna stranka: nextCursor null.  Pripaja, nemaze.
  const proto::Json last = proto::Json::parse(
      R"({"data": [{"id": "x", "preview": "p"}], "nextCursor": null})");
  CHECK_EQ(proto::codex::AppendThreadPage(last, &list), std::string());
  CHECK_EQ(list.size(), size_t(3));

  const proto::Json params = proto::codex::ThreadListParams("C:\\demo", "", 50);
  CHECK_EQ(params.value("sortKey", ""), std::string("updated_at"));
  CHECK(!params.contains("cursor"));
  CHECK_EQ(proto::codex::ThreadListParams("C:\\demo", "k", 50)
               .value("cursor", ""),
           std::string("k"));
  // Bez cwd vsetky priecinky: filter v schema je volitelny, prazdny retazec
  // by bol filter na priecinok "".
  CHECK(!proto::codex::ThreadListParams("", "", 50).contains("cwd"));
  CHECK_EQ(params.value("cwd", ""), std::string("C:\\demo"));
}

void TestCodexThreadFolders() {
  TEST("codex: priecinky zo stranky thread/list, najnovsie vlakno");
  const proto::Json page = proto::Json::parse(R"({
    "data": [
      {"id": "a", "cwd": "C:\\demo", "updatedAt": 1788000000},
      {"id": "b", "cwd": "C:\\Prie\u010dinok", "updatedAt": 1788429600},
      {"id": "c", "cwd": "C:\\demo", "updatedAt": 1788100000},
      {"id": "d", "cwd": null, "updatedAt": 1788900000},
      {"id": "e", "updatedAt": 1788900000}
    ],
    "nextCursor": "dalsia"})");
  std::vector<agent::Project> threads;
  CHECK_EQ(proto::codex::AppendThreadFolders(page, &threads),
           std::string("dalsia"));
  CHECK_EQ(threads.size(), size_t(3));
  std::vector<agent::Project> folders =
      proto::codex::FoldersOfThreads(std::move(threads));
  std::sort(folders.begin(), folders.end(),
            [](const agent::Project& a, const agent::Project& b) {
              return a.path < b.path;
            });
  CHECK_EQ(folders.size(), size_t(2));
  if (folders.size() == 2) {
    CHECK_EQ(folders[0].path, std::wstring(L"C:\\Prie\u010Dinok"));
    CHECK_EQ(folders[1].path, std::wstring(L"C:\\demo"));
    CHECK_EQ(folders[1].lastActive, 1788100000LL);
  }
}

void TestSessionSummaryFindsTheHumanPrompt() {
  TEST("sessions: prvy prompt je to, co napisal clovek");
  namespace fs = std::filesystem;
  const fs::path file =
      fs::temp_directory_path() / "agentaloud-summary-test.jsonl";
  // Prve dva 'user' zaznamy nie su prompt: vypis slash prikazu (otvara sa
  // znackou) a vysledok nastroja (nema textovu cast).  Keby sa niektory z nich
  // ratal, session by sa v ohlaseni volala menom, ktore nikto nepovedal.
  WriteFile(file,
            "{\"type\":\"queue-operation\"}\n"
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T08:00:00.000Z\","
            "\"message\":{\"content\":[{\"type\":\"text\","
            "\"text\":\"<command-name>bd prime</command-name>\"}]}}\n"
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T08:00:01.000Z\","
            "\"message\":{\"content\":[{\"type\":\"tool_result\","
            "\"content\":\"vystup\"}]}}\n"
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T08:00:02.000Z\","
            "\"message\":{\"content\":\"prvy\\nriadok\\n\\n  a druhy\"}}\n"
            "{\"type\":\"assistant\",\"timestamp\":\"2026-09-03T08:00:03.000Z\","
            "\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"ano\"}]}}\n"
            "{\"type\":\"last-prompt\"}\n");
  proto::SessionSummary summary;
  CHECK(proto::ReadSessionSummary(file.wstring(), &summary));
  // Zlomy riadkov zliate: toto ide do jednej vety, ktora sa cita nahlas.
  CHECK_EQ(summary.firstPrompt, std::string("prvy riadok a druhy"));
  CHECK_EQ(summary.lastStamp, std::string("2026-09-03T08:00:03.000Z"));
  CHECK_EQ(summary.id, std::wstring(L"agentaloud-summary-test"));
  CHECK(summary.title.empty());

  // Titul: posledny custom-title (/rename) vyhrava nad kazdym ai-title, aj
  // nad neskorsim.  Riadok, ktory meno typu len spomina v texte, titul nie je.
  WriteFile(file,
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T08:00:00.000Z\","
            "\"message\":{\"content\":\"o com je \\\"ai-title\\\"\"}}\n"
            "{\"type\":\"ai-title\",\"aiTitle\":\"prvy model\"}\n"
            "{\"type\":\"custom-title\",\"customTitle\":\"stare meno\"}\n"
            "{\"type\":\"custom-title\",\"customTitle\":\"nove\\nmeno\"}\n"
            "{\"type\":\"ai-title\",\"aiTitle\":\"druhy model\"}\n");
  CHECK(proto::ReadSessionSummary(file.wstring(), &summary));
  CHECK_EQ(summary.title, std::string("nove meno"));
  CHECK_EQ(summary.firstPrompt, std::string("o com je \"ai-title\""));

  // Bez custom-title posledny ai-title; pole, ktore nie je retazec, sa
  // preskoci, nespadne.
  WriteFile(file,
            "{\"type\":\"user\",\"timestamp\":\"2026-09-03T08:00:00.000Z\","
            "\"message\":{\"content\":\"ahoj\"}}\n"
            "{\"type\":\"ai-title\",\"aiTitle\":\"prvy model\"}\n"
            "{\"type\":\"ai-title\",\"aiTitle\":null}\n");
  CHECK(proto::ReadSessionSummary(file.wstring(), &summary));
  CHECK_EQ(summary.title, std::string("prvy model"));

  // Subor bez jedineho 'user' alebo 'assistant' zaznamu nie je rozhovor.
  WriteFile(file, "{\"type\":\"summary\",\"summary\":\"nic\"}\n");
  CHECK(!proto::ReadSessionSummary(file.wstring(), &summary));
  std::error_code code;
  std::filesystem::remove(file, code);
}

void TestHistoryRestore() {
  TEST("history: zo suboru na disku vzniknu tie iste bloky ako zo streamu");
  namespace fs = std::filesystem;
  const fs::path file =
      fs::temp_directory_path() / "agentaloud-history-test.jsonl";
  // Uroven 1: vstup je vymysleny, ale netestuje sa format -- ktore tvary na
  // disku su, je odmerane nad korpusom (191 suborov, 35 229 zaznamov) a stoji
  // v claude-gui-lkk.7.4.  Tu sa testuje delenie: co je prompt, co je
  // strojopis, co je prerusenie a co sa vyhodi este v proto/.
  WriteFile(
      file,
      // Typy, ktore ma disk navyse a stream ich nepozna.  Ked prejdu do
      // transkriptu, zaratuju sa ako neznamy zaznam -- a prave to je alarm,
      // ktory sleduje soak.  Musia sa odfiltrovat uz v proto/.
      "{\"type\":\"queue-operation\"}\n"
      "{\"type\":\"mode\",\"mode\":\"default\"}\n"
      // Periodicka sprava CLI o kontexte: isMeta, teda nie prompt.
      "{\"type\":\"user\",\"isMeta\":true,"
      "\"message\":{\"content\":\"## Context Usage\"}}\n"
      // set_model z F5 je na disku lokalny /model, tri `user` zaznamy
      // (tools/probe_set_model.notes.md); ziadny z nich nie je prompt --
      // ani /model, hoci iny slash prikaz uz prompt je (TestPromptAnchor):
      // citatel ho nenapisal, stlacil F5.
      "{\"type\":\"user\",\"message\":{\"content\":"
      "\"<local-command-caveat>The command below was run directly in "
      "Claude Code</local-command-caveat>\"}}\n"
      "{\"type\":\"user\",\"message\":{\"content\":"
      "\"<command-name>/model</command-name>\\n"
      "            <command-args>haiku</command-args>\"}}\n"
      "{\"type\":\"user\",\"message\":{\"content\":"
      "\"<local-command-stdout>Set model to `haiku (claude-haiku-5-5)`"
      "</local-command-stdout>\"}}\n"
      "{\"type\":\"user\",\"uuid\":\"p1\","
      "\"message\":{\"content\":\"co robi tento subor\"}}\n"
      "{\"type\":\"assistant\",\"uuid\":\"a1\",\"message\":{\"content\":[{"
      "\"type\":\"thinking\",\"thinking\":\"treba sa pozriet\"}]}}\n"
      "{\"type\":\"assistant\",\"uuid\":\"a2\",\"message\":{\"content\":[{"
      "\"type\":\"text\",\"text\":\"Pozriem sa.\"}]}}\n"
      "{\"type\":\"assistant\",\"message\":{\"content\":[{"
      "\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"Bash\","
      "\"input\":{\"command\":\"ls\"}}]}}\n"
      "{\"type\":\"user\",\"message\":{\"content\":[{"
      "\"type\":\"tool_result\",\"tool_use_id\":\"toolu_1\","
      "\"content\":\"a.txt\"}]}}\n"
      // Prompt poslany pocas tahu, ktory CLI vstrebalo do beziaceho tahu:
      // na disku nema user zaznam, len tuto prilohu (claude-gui-lkk.83).
      // Zo stdin chodi bez origin, z terminalu s origin human.
      // Kotva je source_uuid, uuid ozveny -- vlastny uuid prilohy je novy
      // (tools/probe_anchor_claude.notes.md).
      "{\"type\":\"attachment\",\"uuid\":\"att\","
      "\"attachment\":{\"type\":\"queued_command\",\"source_uuid\":\"p2\","
      "\"prompt\":[{\"type\":\"text\",\"text\":\"a este datum\"}],"
      "\"commandMode\":\"prompt\"}}\n"
      // Ta ista priloha, ale hlasenie subagenta a ulohy na pozadi: ani jedno
      // nenapisal citatel.
      "{\"type\":\"attachment\",\"isMeta\":true,\"attachment\":{"
      "\"type\":\"queued_command\",\"prompt\":\"sprava subagenta\","
      "\"commandMode\":\"prompt\",\"origin\":{\"kind\":\"peer\"}}}\n"
      "{\"type\":\"attachment\",\"attachment\":{\"type\":\"queued_command\","
      "\"prompt\":\"<task-notification>\",\"commandMode\":\"task-notification\"}}\n"
      // Znacka CLI, nie veta pouzivatela: ma z nej byt blok Interrupted, ten
      // isty, aky pise ziva cesta pri Esc.
      "{\"type\":\"user\",\"message\":{\"content\":"
      "\"[Request interrupted by user for tool use]\"}}\n"
      // Rozhovor subagenta.  Vlozeny medzi tieto by sa cital, akoby si Claude
      // odpovedal sam.
      "{\"type\":\"assistant\",\"isSidechain\":true,"
      "\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"subagent\"}]}}\n"
      "{\"type\":\"last-prompt\"}\n");

  std::vector<proto::Json> records;
  CHECK(proto::ReadSessionRecords(file.wstring(), &records));
  CHECK_EQ(records.size(), size_t{11});

  model::Transcript transcript;
  const model::HistoryCounts counts =
      model::RestoreHistory(proto::TranslateHistory(records), &transcript);
  CHECK_EQ(counts.prompts, size_t{2});
  CHECK_EQ(counts.blocks, size_t{7});

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
  // Ziadny neznamy zaznam: disk ich ma vyse desat druhov a ani jeden sa
  // k transkriptu nedostal.
  CHECK_EQ(transcript.unknownCount(), size_t{0});

  const std::vector<model::Block>& blocks = transcript.blocks();
  CHECK_EQ(blocks.size(), size_t{7});
  CHECK(blocks[0].kind == model::BlockKind::UserPrompt);
  CHECK(blocks[1].kind == model::BlockKind::Thinking);
  CHECK(blocks[2].kind == model::BlockKind::AssistantText);
  CHECK(blocks[3].kind == model::BlockKind::ToolUse);
  // Za svojim volanim, nie na konci -- ta iste pravidlo ako naziva.
  CHECK(blocks[4].kind == model::BlockKind::ToolResult);
  CHECK_EQ(blocks[4].toolUseId, std::string("toolu_1"));
  // Tam, kde ho model dostal: za vysledkom nastroja.
  CHECK(blocks[5].kind == model::BlockKind::UserPrompt);
  CHECK_EQ(blocks[5].body, std::wstring(L"a este datum"));
  CHECK(blocks[6].kind == model::BlockKind::Interrupted);
  CHECK_EQ(blocks[0].body, std::wstring(L"co robi tento subor"));
  // Kotvy trvalych zaloziek: uuid zaznamu, id volania, a pri vstrebanom
  // prompte uuid ozveny.  Znacka prerusenia je nasa a kotvu nema.
  CHECK_EQ(blocks[0].sourceId, std::string("p1"));
  CHECK_EQ(blocks[1].sourceId, std::string("a1"));
  CHECK_EQ(blocks[2].sourceId, std::string("a2"));
  CHECK_EQ(blocks[3].sourceId, std::string("toolu_1"));
  CHECK_EQ(blocks[4].sourceId, std::string("toolu_1"));
  CHECK_EQ(blocks[5].sourceId, std::string("p2"));
  CHECK(blocks[6].sourceId.empty());

  // Subor bez jedineho zaznamu, z ktoreho by bol blok, nie je historia:
  // prazdny prepis potom nie je obnovena session, len prazdna.
  WriteFile(file, "{\"type\":\"summary\",\"summary\":\"nic\"}\n");
  CHECK(!proto::ReadSessionRecords(file.wstring(), &records));
  CHECK(!proto::ReadSessionRecords(L"C:\\demo\\niet-taketo.jsonl", &records));

  std::error_code code;
  fs::remove(file, code);
}

void TestSessionFilePath() {
  TEST("sessions: cesta k suboru rozhovoru");
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / "agentaloud-path-test";
  _wputenv_s(L"CLAUDE_CONFIG_DIR", root.wstring().c_str());
  CHECK_EQ(proto::SessionFilePath(L"C:\\b\\mluv", L"abc-123"),
           (root / "projects" / "C--b-mluv" / "abc-123.jsonl").wstring());
  // --resume berie aj titul session, nie len id.  Cesta z titulu je cesta,
  // ktora neexistuje, a to je odpoved volajuceho, nie chyba; prazdne id vsak
  // cestu nema vobec, inak by z neho vznikol adresar s ".jsonl" na konci.
  CHECK(proto::SessionFilePath(L"C:\\b\\mluv", L"").empty());
  // CLAUDE_CONFIG_DIR z nastaveni (agent::Program) dostane len dieta, nie
  // tento proces.  Vyhrava nad nasim, inak by zoznam a historia citali iny
  // domov, nez do ktoreho CLI pise (claude-gui-lkk.72).
  CHECK_EQ(proto::SessionFilePath(L"C:\\b\\mluv", L"abc-123", L"D:\\prenosny"),
           std::wstring(L"D:\\prenosny\\projects\\C--b-mluv\\abc-123.jsonl"));
  _wputenv_s(L"CLAUDE_CONFIG_DIR", L"");
}

void TestProgramFind() {
  TEST("agent::Program: premenna prostredia podla mena");
  agent::Program program;
  program.environment = {{L"CODEX_HOME", L"D:\\a"},
                         {L"Path", L"x"},
                         {L"codex_home", L"D:\\b"}};
  // Windows mena porovnava bez ohladu na velkost pismen, a ked je meno
  // dvakrat, plati posledne -- tak ho dostane aj dieta.
  const std::wstring* home = program.Find(L"Codex_Home");
  CHECK(home != nullptr && *home == L"D:\\b");
  CHECK(program.Find(L"CODEX") == nullptr);
  CHECK(agent::Program{}.Find(L"PATH") == nullptr);
}

void TestProjectKey() {
  TEST("sessions: meno adresara projektu");
  // Overene na skutocnom adresari: C:\vcs\github.com\lpintes\claude-gui ->
  // C--vcs-github-com-lpintes-claude-gui.
  CHECK_EQ(proto::ProjectKey(L"C:\\vcs\\github.com\\lpintes\\claude-gui"),
           std::wstring(L"C--vcs-github-com-lpintes-claude-gui"));
  // Lomka na konci by pridala pomlcku a poslala hladanie do neexistujuceho
  // adresara; koren si ju necha, lebo "C:" bez nej nie je cesta.
  CHECK_EQ(proto::ProjectKey(L"C:\\b\\mluv\\"), std::wstring(L"C--b-mluv"));
  CHECK_EQ(proto::ProjectKey(L"C:\\"), std::wstring(L"C--"));
}

void TestFixtureBasic(const std::string& dir) {
  TEST("fixtura basic: vsetky druhy blokov, ziadny neznamy zaznam");
  bool ok = false;
  const auto records = ReadJsonl(dir + "/basic.jsonl", &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__,
         "chyba " + dir + "/basic.jsonl -- spusti tools/make_fixtures.py");
    return;
  }
  CHECK(records.size() > 20);

  // Kazdy assistant zaznam skutocneho streamu menuje model, ktory ho napisal
  // -- z toho zije model v stavovom riadku (claude-gui-lkk.40). Keby CLI
  // prestalo posielat parent_tool_use_id: null alebo message.model, zistilo by
  // sa to tu, nie tak, ze bar potichu zostane na system/init.
  size_t assistants = 0;
  size_t named = 0;
  for (const proto::Json& record : records) {
    if (record.value("type", std::string()) != "assistant") continue;
    ++assistants;
    std::string answered;
    if (proto::ParseAnsweringModel(record, &answered)) ++named;
  }
  CHECK(assistants > 0);
  CHECK_EQ(named, assistants);

  model::Transcript transcript;
  std::string problem;
  if (!Replay(records, &transcript, &problem)) {
    Fail(__FILE__, __LINE__, "invariant: " + problem);
    return;
  }

  const auto counts = CountKinds(transcript);
  CHECK(counts.count(model::BlockKind::AssistantText) > 0);
  CHECK(counts.count(model::BlockKind::ToolUse) > 0);
  CHECK(counts.count(model::BlockKind::ToolResult) > 0);
  // Thinking sa tu NEOCAKAVA, a nie je to zlava.  CLI od verzie 2.1.260
  // posiela bloky `thinking` s prazdnym textom -- ostane z nich len podpis --
  // takze Transcript z nich blok nespravi a spravit ani nema.  Fixtura, ktora
  // premyslanie este nesie, je thinking.jsonl a je zamrznuta; testuje ju
  // TestFixtureThinking.  Podrobnosti su v claude-gui-lkk.35.

  // Stream nema typ, o ktorom by sme nevedeli.  Toto je tá kontrola, ktora
  // ohlasi, ze Anthropic pridal zaznam -- ale az po pregenerovani fixtury,
  // preto k nej patri soak nizsie.
  if (transcript.unknownCount() != 0) {
    std::string types;
    for (const std::string& type : transcript.unknownTypes()) {
      types += " " + type;
    }
    Fail(__FILE__, __LINE__, "neznamе typy zaznamov:" + types);
  }

  // Kazde volanie nastroja ma svoj vysledok a naopak.
  std::set<std::string> used;
  std::set<std::string> resulted;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolUse) used.insert(block.toolUseId);
    if (block.kind == model::BlockKind::ToolResult) {
      resulted.insert(block.toolUseId);
    }
  }
  CHECK(!used.empty());
  CHECK_EQ(used, resulted);

  // Aspon jeden vysledok je chybovy -- fixtura o to schvalne ziada
  // (`cat neexistujuci-subor.txt`).
  bool sawError = false;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolResult && block.isError) {
      sawError = true;
    }
  }
  CHECK(sawError);
}

void TestFixtureDenied(const std::string& dir) {
  TEST("fixtura denied: zamietnutie pravidlom je vlastny blok");
  bool ok = false;
  const auto records = ReadJsonl(dir + "/denied.jsonl", &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__,
         "chyba " + dir + "/denied.jsonl -- spusti tools/make_fixtures.py");
    return;
  }

  model::Transcript transcript;
  std::string problem;
  if (!Replay(records, &transcript, &problem)) {
    Fail(__FILE__, __LINE__, "invariant: " + problem);
    return;
  }

  const auto counts = CountKinds(transcript);
  CHECK(counts.count(model::BlockKind::PermissionDenied) > 0);
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::PermissionDenied) {
      // Obsah, nie mechanika: zamietnutie sa nikdy nezbaluje.
      CHECK(!block.collapsed);
      CHECK(!model::IsMechanism(block.kind));
    }
  }
}

void TestFixtureClaudeNoAuth(const std::string& dir) {
  TEST("fixtura claude-noauth: neprihlasene CLI je jedna udalost portu");
  // Zo zaznamu tools/probe_noauth.py (claude-gui-lkk.71.2): prazdny
  // CLAUDE_CONFIG_DIR, jeden prompt.  Proces bezi dalej, takze ziadne
  // SessionEnded -- neprihlasenie je stav, nie koniec.
  bool ok = false;
  const auto records = ReadJsonl(dir + "/claude-noauth.jsonl", &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__,
         "chyba " + dir + "/claude-noauth.jsonl -- spusti "
         "tools/make_fixtures.py --from-log");
    return;
  }
  proto::Translator translator;
  std::vector<agent::Event> events;
  for (const proto::Json& record : records) {
    for (agent::Event& event : translator.Translate(record)) {
      events.push_back(std::move(event));
    }
  }
  CHECK_EQ(EventsOf<agent::SignInRequired>(events).size(), size_t{1});
  // "Please run /login" je pokyn pre terminal; namiesto neho hovori panel.
  CHECK(EventsOf<agent::AssistantText>(events).empty());
  CHECK(EventsOf<agent::SessionEnded>(events).empty());
  CHECK_EQ(EventsOf<agent::TurnEnded>(events).size(), size_t{1});
  // "<synthetic>" nie je model; stavovy riadok zostava na system/init.
  for (const agent::ModelChanged& changed :
       EventsOf<agent::ModelChanged>(events)) {
    CHECK(changed.model.front() != '<');
  }

  // Ten isty zaznam z disku po --resume: vtedy neprihlaseny neznamena teraz.
  CHECK(EventsOf<agent::SignInRequired>(proto::TranslateHistory(records,
                                                                nullptr))
            .empty());
}

void TestClaudeSignInUrl() {
  TEST("claude auth login: adresa z riadku stdout");
  // Riadky z tools/probe_noauth.py login (claude-gui-lkk.71.4), adresa
  // skratena.  Koniec riadku z rury moze byt \r\n.
  std::string url;
  CHECK(!proto::ParseSignInUrl("Opening browser to sign in\xE2\x80\xA6", &url));
  CHECK(proto::ParseSignInUrl(
      "If the browser didn't open, visit: "
      "https://claude.com/cai/oauth/authorize?code=true&state=x\r",
      &url));
  CHECK_EQ(url,
           std::string("https://claude.com/cai/oauth/authorize?code=true&state=x"));
  CHECK(!proto::ParseSignInUrl("Paste code here if prompted > ", &url));
}

void TestFixtureThinking(const std::string& dir) {
  TEST("fixtura thinking: blok premyslania s obsahom, zamrznuty");
  // ZAMRZNUTA FIXTURA, a jedina taka.  make_fixtures.py ju nikdy nezapisuje
  // a nesmie sa pregenerovat, lebo pregenerovat sa uz neda: CLI prestalo
  // posielat text premyslania.  Odmerane nad korpusom -- 197 suborov, cez
  // 6000 casti `thinking`, z toho text ma 32 a vsetkych 32 je z CLI 2.1.258
  // a modelu haiku (2. 9. 2026); na 2.1.260 a 2.1.263 uz ma haiku nulu, a
  // opus a sonnet nemali text ani raz, na ziadnej verzii.
  //
  // Preco to teda v repozitari zostava: `MakeThinking` a vykreslenie bloku
  // premyslania v appke stale su, a toto je jediny skutocny zaznam, na ktorom
  // sa daju overit.  Je to dokaz o tvare, nie zaruka, ze sa ten tvar vrati.
  bool ok = false;
  const auto records = ReadJsonl(dir + "/thinking.jsonl", &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__,
         "chyba " + dir + "/thinking.jsonl -- NEGENERUJE sa, je zamrznuta; "
         "vrat ju z gitu");
    return;
  }

  model::Transcript transcript;
  std::string problem;
  if (!Replay(records, &transcript, &problem)) {
    Fail(__FILE__, __LINE__, "invariant: " + problem);
    return;
  }

  const auto counts = CountKinds(transcript);
  CHECK(counts.count(model::BlockKind::Thinking) > 0);
  // A s obsahom.  Prave prazdny text je to, co sa zmenilo, takze fixtura,
  // z ktorej by ostali same prazdne bloky, by uz nedokazovala nic.
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::Thinking) {
      CHECK(!block.body.empty());
    }
  }
}

void TestFixtureDisk(const std::string& dir) {
  TEST("fixtura disk: historia zo skutocneho suboru session");
  namespace fs = std::filesystem;
  const fs::path file = fs::path(dir) / "disk.jsonl";

  // Najprv surovo, aby bolo dokazane, ze je to naozaj DISKOVY subor a nie
  // odlozena kopia streamu: format disku ma vlastne typy zaznamov a prave
  // tie ma proto/ odfiltrovat.  Bez tejto kontroly by test presiel aj nad
  // suborom, v ktorom niet co filtrovat, a nedokazoval by nic.
  bool ok = false;
  const auto raw = ReadJsonl(file.string(), &ok);
  if (!ok || raw.empty()) {
    Fail(__FILE__, __LINE__,
         "chyba " + dir + "/disk.jsonl -- spusti tools/make_fixtures.py");
    return;
  }
  size_t diskOnly = 0;
  for (const proto::Json& record : raw) {
    const std::string type = record.value("type", std::string());
    if (type != "user" && type != "assistant") ++diskOnly;
  }
  CHECK(diskOnly > 0);

  std::vector<proto::Json> records;
  CHECK(proto::ReadSessionRecords(file.wstring(), &records));
  CHECK(records.size() < raw.size());
  CHECK(!records.empty());

  model::Transcript transcript;
  const model::HistoryCounts counts =
      model::RestoreHistory(proto::TranslateHistory(records), &transcript);
  // Prave tolko, kolko je promptov v TURNS (tools/make_fixtures.py).  Disk
  // pise do `user` zaznamov aj vysledky nastrojov a vlastne hlasky CLI, takze
  // toto cislo je kontrola, ze HumanPromptText ich odlisil na skutocnom
  // subore, nie len na vymyslenom v TestHistoryRestore.
  CHECK_EQ(counts.prompts, size_t{4});
  CHECK(counts.blocks > 0);

  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
  // Ziadny neznamy typ: co disk ma navyse, ostalo v proto/.  Keby to prislo
  // az sem, zvonil by alarm soaku pre uplne bezny pripad.
  CHECK_EQ(transcript.unknownCount(), size_t{0});

  const auto kinds = CountKinds(transcript);
  CHECK(kinds.count(model::BlockKind::UserPrompt) > 0);
  CHECK(kinds.count(model::BlockKind::AssistantText) > 0);
  CHECK(kinds.count(model::BlockKind::ToolUse) > 0);
  CHECK(kinds.count(model::BlockKind::ToolResult) > 0);

  // Vysledok za svojim volanim aj po prehrati z disku -- na disku su tie dva
  // zaznamy susedne len nahodou a vazbu drzi id, nie poradie.
  std::set<std::string> used;
  std::set<std::string> resulted;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolUse) used.insert(block.toolUseId);
    if (block.kind == model::BlockKind::ToolResult) {
      resulted.insert(block.toolUseId);
    }
  }
  CHECK(!used.empty());
  CHECK_EQ(used, resulted);
  // Kazdy blok z disku ma kotvu -- uuid zaznamu, id volania.
  CHECK(CheckAnchors(transcript, __FILE__, __LINE__) > 0);

  // Prvy prompt je prvy z TURNS a je to text, ktory napisal clovek -- nie
  // strojopis, ktory CLI zapisuje do tych istych zaznamov.
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::UserPrompt) {
      CHECK_EQ(block.body,
               std::wstring(L"Odpovedz jednou vetou: na co je subor "
                            L"README.md?"));
      break;
    }
  }

  // A este raz cez zhrnutie, ktorym sa vyberá najnovsia session: cas sa vo
  // fixture nahradzuje stabilnym, ale PLATNYM ISO 8601 prave preto, aby sa
  // tato cesta dala testovat nad realnym suborom (invariant 15).
  proto::SessionSummary summary;
  CHECK(proto::ReadSessionSummary(file.wstring(), &summary));
  CHECK(!summary.lastStamp.empty());
  CHECK_EQ(summary.firstPrompt,
           std::string("Odpovedz jednou vetou: na co je subor README.md?"));
}

// ----------------------------------------------------------------- 3. soak

// Zaznam session na disku NIE JE ten isty format ako stream: ma navyse
// attachment, queue-operation, atis-latch a last-prompt, a nema system/init,
// result ani rate_limit_event.  Spolocne su assistant a user, teda prave tie,
// z ktorych sa robia bloky.  Toto je zoznam typov, o ktorych vieme, ze do
// transkriptu nepatria -- cokolvek mimo neho je novinka a stoji za pozretie.
//
// Zoznam vznikol behom soaku nad 133 realnymi session (26 981 blokov), nie
// citanim dokumentacie -- polovicu z neho by som si nevymyslel.  Dva z nich
// stoja za pozornost v kroku 7: `mode` a `permission-mode` su zmeny stavu
// session, takze obnovenie session, ktore ich ignoruje, obnovi transkript
// spravne, ale rezim nie.
//
// Trojica api-request* (od CLI 2.1.294) je zaznam poziadavky na API:
// api-request-shape nesie cely systemovy prompt a nastroje, api-request-blob
// obsah sprav.  Do fixtury preto nesmu (claude-gui-lkk.84).
const char* const kKnownDiskOnlyTypes[] = {
    "attachment", "queue-operation", "atis-latch", "last-prompt",
    "summary", "file-history-snapshot", "system",
    "agent-name", "agent-setting", "ai-title", "artifact-autoreact-ledger",
    "artifact-comment-monitor", "bridge-session", "cost-state",
    "file-history-delta", "frame-link", "mode", "permission-mode",
    "pr-link", "custom-title", "dev-mods",
    "api-request", "api-request-blob", "api-request-shape",
};

void SoakOverCorpus(const std::string& root) {
  TEST("soak: sukromny korpus");
  std::printf("\n  soak nad %s\n", root.c_str());

  // Ziadny <filesystem>: staci nam zoznam suborov, ktory si necha dodat
  // volajuci cez AGENTALOUD_CORPUS_LIST, alebo ho vyrobi shell.
  std::ifstream list(root);
  if (!list) {
    Fail(__FILE__, __LINE__, "nedá sa otvorit zoznam suborov: " + root);
    return;
  }

  std::set<std::string> unknown;
  size_t files = 0;
  size_t blocks = 0;
  size_t restoredFiles = 0;
  size_t restoredBlocks = 0;
  size_t restoredPrompts = 0;
  std::string path;
  while (std::getline(list, path)) {
    if (!path.empty() && path.back() == '\r') path.pop_back();
    if (path.empty()) continue;
    bool ok = false;
    const auto records = ReadJsonl(path, &ok);
    if (!ok) continue;
    ++files;

    model::Transcript transcript;
    std::string problem;
    if (!Replay(records, &transcript, &problem)) {
      Fail(__FILE__, __LINE__, path + ": " + problem);
      continue;
    }
    blocks += transcript.blocks().size();
    // Ziadny riadiaci znak v bufferi -- nad skutocnymi datami, nie nad
    // vymyslenym vstupom. NUL by widgetu utrhol zvysok bloku (viz
    // EscapeControls), zvysok by NVDA precitala ako nic. Hlasi sa prvy vyskyt
    // a subor, lebo tie dva udaje staci na to, aby sa dal najst.
    for (wchar_t character : transcript.Text()) {
      if (character == L'\n' || character == L'\t') continue;
      if (character >= 0x20 && character != 0x7F) continue;
      char detail[64] = {};
      std::snprintf(detail, sizeof(detail), ": riadiaci znak 0x%02X v prepise",
                    static_cast<unsigned>(character));
      Fail(__FILE__, __LINE__, path + detail);
      break;
    }
    for (const std::string& type : transcript.unknownTypes()) {
      bool known = false;
      for (const char* candidate : kKnownDiskOnlyTypes) {
        if (type == candidate) known = true;
      }
      if (!known) unknown.insert(type);
    }

    // Druhy priechod, a je to ina otazka nez ten prvy.  Vyssie sa subor cita
    // tak, akoby prisiel po drote -- tym sa najdu nezname typy zaznamov.  Tu
    // sa cita tak, ako ho cita obnovenie session: cez proto::
    // ReadSessionRecords a model::RestoreHistory, cize aj s promptami, ktore
    // ziva cesta do transkriptu nedava.  Tvrdi sa to iste, co pri kazdej
    // davke zo streamu -- ze mapa rozsahov sedi a ze v bufferi nie je riadiaci
    // znak -- lebo prave to je jedine, co sa nad cudzimi datami tvrdit da.
    std::vector<proto::Json> shared;
    if (!proto::ReadSessionRecords(model::Utf16FromUtf8(path), &shared)) {
      continue;
    }
    model::Transcript restored;
    const model::HistoryCounts counts =
        model::RestoreHistory(proto::TranslateHistory(shared), &restored);
    ++restoredFiles;
    restoredBlocks += counts.blocks;
    restoredPrompts += counts.prompts;
    if (!restored.CheckInvariants(&problem)) {
      Fail(__FILE__, __LINE__, path + " (obnovenie): " + problem);
      continue;
    }
    // Ziadny neznamy zaznam: proto/ ma zo suboru prepustit prave tie typy,
    // z ktorych transkript vie robit bloky, a nic ine.
    if (restored.unknownCount() != 0) {
      Fail(__FILE__, __LINE__, path + " (obnovenie): neznamy zaznam presiel");
    }
    for (wchar_t character : restored.Text()) {
      if (character == L'\n' || character == L'\t') continue;
      if (character >= 0x20 && character != 0x7F) continue;
      char detail[80] = {};
      std::snprintf(detail, sizeof(detail),
                    " (obnovenie): riadiaci znak 0x%02X v prepise",
                    static_cast<unsigned>(character));
      Fail(__FILE__, __LINE__, path + detail);
      break;
    }
  }

  std::printf("  %zu suborov, %zu blokov\n", files, blocks);
  std::printf("  obnovenie: %zu suborov, %zu blokov, %zu promptov\n",
              restoredFiles, restoredBlocks, restoredPrompts);
  CHECK(files > 0);
  CHECK(restoredFiles > 0);
  // Prompty su prave to, co obnovenie vie a ziva cesta zo streamu nie -- keby
  // ich nebolo ani jeden, filter na strojopis by bral vsetko.
  CHECK(restoredPrompts > 0);
  if (!unknown.empty()) {
    std::string types;
    for (const std::string& type : unknown) types += " " + type;
    Fail(__FILE__, __LINE__, "neocakavane typy zaznamov:" + types);
  }
}

}  // namespace

// ------------------------------------------------------------- Codex

void TestCodexModes() {
  TEST("codex: rezimy su predvolby nad approval x sandbox x plan");
  using namespace proto::codex;
  const agent::Capabilities capabilities = CodexCapabilities();
  // Kazda predvolba sa da nastavit a z nastavenia sa precita spat ako ona.
  // Tvar sandboxPolicy je ten, ktory vracia thread/settings/updated
  // (odmerane, c:/b/codex-probe/logs/noturn.log).
  for (const char* mode :
       {kModeDefault, kModeAuto, kModeReadOnly, kModeFullAccess}) {
    ModeSettings settings;
    CHECK(SettingsForMode(mode, &settings));
    CHECK(settings.permissions);
    CHECK_EQ(ModeFromSettings(settings.approvalPolicy, settings.sandboxPolicy,
                              settings.reviewer, settings.collaboration),
             std::string(mode));
    CHECK(agent::FindMode(capabilities, mode) != nullptr);
    // Recenzent sa posiela vzdy: vynechany zostane z predosleho rezimu
    // (odmerane, never-settings.log), takze odchod z auto by ho vzal so sebou.
    CHECK(!settings.reviewer.empty());
  }
  // Auto sa od normalneho lisi len recenzentom.
  ModeSettings normal, automatic;
  CHECK(SettingsForMode(kModeDefault, &normal));
  CHECK(SettingsForMode(kModeAuto, &automatic));
  CHECK_EQ(normal.reviewer, std::string("user"));
  CHECK_EQ(automatic.reviewer, std::string("auto_review"));
  CHECK_EQ(automatic.approvalPolicy, normal.approvalPolicy);
  CHECK_EQ(automatic.sandbox, normal.sandbox);
  // Nehlaseny recenzent je predvoleny "user" -- tak to hovori schema.
  CHECK_EQ(ModeFromSettings("on-request", {{"type", "workspaceWrite"}}, "",
                            "default"),
           std::string(kModeDefault));
  // Recenzent pri read-only nie je ziadna predvolba.
  CHECK_EQ(ModeFromSettings("on-request", {{"type", "readOnly"}}, "auto_review",
                            "default"),
           std::string(kModeCustom));
  ModeSettings plan;
  CHECK(SettingsForMode(kModePlan, &plan));
  CHECK(!plan.permissions);
  CHECK_EQ(plan.collaboration, std::string("plan"));
  // Plan prebije ostatne osi: je to sposob prace, nie povolenie.
  CHECK_EQ(ModeFromSettings("never", {{"type", "dangerFullAccess"}}, "user",
                            "plan"),
           std::string(kModePlan));
  // Sondy bezali v untrusted + read-only, co ziadna predvolba nie je.
  CHECK_EQ(ModeFromSettings("untrusted", {{"type", "readOnly"}}, "user",
                            "default"),
           std::string(kModeCustom));
  ModeSettings custom;
  CHECK(!SettingsForMode(kModeCustom, &custom));
  CHECK(agent::FindMode(capabilities, kModeCustom) != nullptr);

  // Shift+Tab: normalny -> auto -> planovanie -> len citanie -> normalny.
  // Plny pristup v cykle nie je a z neho sa ide na druhy rezim cyklu.
  CHECK_EQ(agent::NextMode(capabilities, kModeDefault),
           std::string(kModeAuto));
  CHECK_EQ(agent::NextMode(capabilities, kModeAuto), std::string(kModePlan));
  CHECK_EQ(agent::NextMode(capabilities, kModePlan),
           std::string(kModeReadOnly));
  CHECK_EQ(agent::NextMode(capabilities, kModeReadOnly),
           std::string(kModeDefault));
  CHECK_EQ(agent::NextMode(capabilities, kModeFullAccess),
           std::string(kModeAuto));

  // Poradie sprav pri zmene: odpoved {} pride PRED thread/settings/updated
  // (odmerane, noturn.log).  Dve rychle stlacenia nesmu cuvnut na hlasenie,
  // ktore je starsie nez posledne stlacenie.
  ModeTracker tracker;
  tracker.Seed(kModeAuto);
  tracker.Reported(kModeAuto);
  tracker.Requested(kModePlan);
  tracker.Requested(kModeReadOnly);
  tracker.Answered(true);
  tracker.Reported(kModePlan);  // hlasenie k prvemu stlaceniu
  CHECK_EQ(tracker.current(), std::string(kModeReadOnly));
  tracker.Answered(true);
  tracker.Reported(kModeReadOnly);
  CHECK_EQ(tracker.current(), std::string(kModeReadOnly));
  // Odmietnutie vrati posledne slovo servera, nie rezim pred stlacenim.
  tracker.Requested(kModeAuto);
  tracker.Answered(false);
  CHECK_EQ(tracker.current(), std::string(kModeReadOnly));
  // Zmena, ktoru nikto nepytal (zaciatok tahu so starym nastavenim), plati.
  tracker.Reported(kModeFullAccess);
  CHECK_EQ(tracker.current(), std::string(kModeFullAccess));
}

// Prehra fixturu Codexu cez jeden prekladac a po kazdej sprave skontroluje
// invarianty prepisu.  `onMessage` dostane kazdu spravu este pred prekladom
// -- teda vtedy, ked sa adapter na serverovu poziadavku pozera.
struct CodexReplay {
  std::vector<proto::Json> messages;
  std::vector<agent::Event> events;
  model::Transcript transcript;
  proto::codex::Translator translator;
};

bool ReplayCodex(const std::string& path, CodexReplay* replay,
                 const std::function<void(const proto::Json&,
                                          const proto::codex::Translator&)>&
                     onMessage = nullptr) {
  bool ok = false;
  replay->messages = ReadJsonl(path, &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__,
         "chyba " + path + " -- spusti tools/make_codex_fixtures.py");
    return false;
  }
  for (const proto::Json& message : replay->messages) {
    if (onMessage) onMessage(message, replay->translator);
    std::vector<agent::Event> batch = replay->translator.Translate(message);
    replay->events.insert(replay->events.end(), batch.begin(), batch.end());
    replay->transcript.Append(batch);
    std::string problem;
    if (!replay->transcript.CheckInvariants(&problem)) {
      Fail(__FILE__, __LINE__, "invariant: " + problem);
      return false;
    }
  }
  if (replay->transcript.unknownCount() != 0) {
    std::string types;
    for (const std::string& type : replay->transcript.unknownTypes()) {
      types += " " + type;
    }
    Fail(__FILE__, __LINE__, path + ": nezname spravy:" + types);
  }
  return true;
}

// Kazde volanie v prepise ma svoj vysledok -- okrem tych, ktore su v `open`.
void CheckCallsHaveResults(const model::Transcript& transcript,
                           size_t open = 0) {
  std::set<std::string> used;
  std::set<std::string> resulted;
  for (const model::Block& block : transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolUse) used.insert(block.toolUseId);
    if (block.kind == model::BlockKind::ToolResult) {
      resulted.insert(block.toolUseId);
    }
  }
  CHECK(!used.empty());
  CHECK_EQ(used.size(), resulted.size() + open);
  for (const std::string& id : resulted) CHECK(used.count(id) == 1);
}

void TestCodexFixtureMulti(const std::string& dir) {
  TEST("codex fixtura multi: prikazy, chyba, zamietnutie, medzitext");
  CodexReplay replay;
  size_t approvals = 0;
  if (!ReplayCodex(dir + "/codex-multi.jsonl", &replay,
                   [&](const proto::Json& message,
                       const proto::codex::Translator& translator) {
                     if (proto::codex::KindOf(message) !=
                         proto::codex::MessageKind::ServerRequest) {
                       return;
                     }
                     ++approvals;
                     // Povolenie na prikaz menuje polozku; volanie z nej
                     // poskladal item/started, ktory prisiel tesne pred nim.
                     agent::ToolCall call;
                     CHECK(translator.FindCall(
                         message["params"]["itemId"].get<std::string>(),
                         &call));
                     CHECK(call.kind == agent::ToolKind::Shell);
                   })) {
    return;
  }
  CHECK_EQ(approvals, size_t{3});

  // Citatelny prikaz, nie obal pwsh -Command '...'.
  const auto calls = EventsOf<agent::ToolCallStarted>(replay.events);
  CHECK_EQ(calls.size(), size_t{3});
  CHECK_EQ(calls[1].call.primary, std::string("git log"));
  CHECK_EQ(calls[1].call.name, std::string("shell"));

  const auto results = EventsOf<agent::ToolCallFinished>(replay.events);
  CHECK_EQ(results.size(), size_t{3});
  CHECK(!results[0].result.isError);
  CHECK_EQ(results[0].result.text, std::string("prvy\r\ndruhy"));
  CHECK(results[1].result.isError);  // fatal: not a git repository
  CHECK(results[2].result.isError);  // whoami, zamietnute
  CHECK_EQ(results[2].result.text, std::string("zamietnuté"));

  // Oba druhy textu asistenta: medzitext aj odpoved, v poradi prichodu.
  CHECK(EventsOf<agent::AssistantText>(replay.events).size() >= 2);
  CheckCallsHaveResults(replay.transcript);

  // Model a kontext, ktore panel ukazuje.
  const auto models = EventsOf<agent::ModelChanged>(replay.events);
  CHECK_EQ(models.size(), size_t{1});
  if (!models.empty()) CHECK_EQ(models[0].model, std::string("gpt-6-luna"));
  const auto context = EventsOf<agent::ContextUsed>(replay.events);
  CHECK(!context.empty());
  if (!context.empty()) CHECK_EQ(context.back().window, 258400LL);
  const auto limits = EventsOf<agent::RateLimitChanged>(replay.events);
  CHECK(!limits.empty());
  if (!limits.empty()) {
    CHECK_EQ(limits.back().windows.size(), size_t{1});
    CHECK_EQ(limits.back().windows[0].minutes, 43200);
  }
  const auto ends = EventsOf<agent::TurnEnded>(replay.events);
  CHECK_EQ(ends.size(), size_t{1});
  if (!ends.empty()) {
    CHECK(ends[0].outcome == agent::TurnOutcome::Completed);
  }
}

void TestCodexFixtureEdit(const std::string& dir) {
  TEST("codex fixtura edit: povolenie suboru bez diffu sa sparuje s polozkou");
  CodexReplay replay;
  bool paired = false;
  if (!ReplayCodex(dir + "/codex-edit.jsonl", &replay,
                   [&](const proto::Json& message,
                       const proto::codex::Translator& translator) {
                     if (message.value("method", std::string()) !=
                         "item/fileChange/requestApproval") {
                       return;
                     }
                     // Ziadost obsah nenesie -- len itemId.
                     CHECK(!message["params"].contains("changes"));
                     agent::ToolCall call;
                     paired = translator.FindCall(
                         message["params"]["itemId"].get<std::string>(), &call);
                     CHECK(call.kind == agent::ToolKind::CreateFile);
                     CHECK(call.newContent.has_value());
                     if (call.newContent) {
                       CHECK_EQ(*call.newContent,
                                std::string("Čaj je lepší než káva.\n"));
                     }
                     CHECK(call.primaryIsPath);
                   })) {
    return;
  }
  CHECK(paired);
  CheckCallsHaveResults(replay.transcript);
  // Jeden riadok s koncovym zlomom je jeden riadok, nie dva.
  bool oneLine = false;
  for (const model::Block& block : replay.transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolUse) {
      oneLine = block.summary.ends_with(L"caj.txt, 1 riadok");
      CHECK(block.body.find(L"súbor: ") == 0);
    }
  }
  CHECK(oneLine);
  // Vytvoreny subor ma za sebou jedno slovo, nie prazdny vystup.
  bool done = false;
  for (const model::Block& block : replay.transcript.blocks()) {
    if (block.kind == model::BlockKind::ToolResult) {
      done = block.summary == L"vytvorené";
    }
  }
  CHECK(done);
}

// Tvary doslova z tools/probe_permission_session.py (CLI 2.1.288, 6. 10.
// 2026, claude-gui-lkk.61): navrhy idu do localSettings, my ich posielame
// spat ako session -- tak platia a nic sa nezapise.
void TestClaudeSessionPermissions() {
  TEST("claude povolenie na session: navrhy CLI s destination session");
  const proto::Json record = proto::Json::parse(R"J(
    {"type":"control_request","request_id":"r1","request":{
      "subtype":"can_use_tool","tool_name":"Bash","display_name":"Bash",
      "input":{"command":"ping -n 1 127.0.0.1"},
      "permission_suggestions":[{"type":"addRules",
        "rules":[{"toolName":"Bash","ruleContent":"ping -n 1 127.0.0.1"}],
        "behavior":"allow","destination":"localSettings"}],
      "decision_reason_type":"other","tool_use_id":"t1"}})J");
  proto::PermissionRequest request;
  CHECK(proto::ParsePermissionRequest(record, &request));
  const proto::Json kept = proto::SessionPermissions(request.suggestions);
  CHECK_EQ(kept, proto::Json::parse(R"J([{"type":"addRules",
        "rules":[{"toolName":"Bash","ruleContent":"ping -n 1 127.0.0.1"}],
        "behavior":"allow","destination":"session"}])J"));
  const proto::Json allow = proto::MakeAllow(request, nullptr, kept);
  CHECK_EQ(allow["response"]["response"]["updatedPermissions"], kept);
  CHECK(!proto::MakeAllow(request, nullptr)["response"]["response"].contains(
      "updatedPermissions"));

  // Ask pravidlo: navrhy nechodia, tlacidlo na session sa neponukne.
  const proto::Json rule = proto::Json::parse(R"J(
    {"type":"control_request","request_id":"r2","request":{
      "subtype":"can_use_tool","tool_name":"Bash","display_name":"Bash",
      "input":{"command":"echo hello"},"decision_reason_type":"rule",
      "tool_use_id":"t2"}})J");
  CHECK(proto::ParsePermissionRequest(rule, &request));
  CHECK(proto::SessionPermissions(request.suggestions).is_null());
}

// Tvar doslova zo sondy bash (claude-gui-lkk.61, zmerane pri lkk.38):
// presmerovanie do suboru nesie blocked_path a ziadny decision_reason_type,
// takze pole Dovod by bez cesty bolo "neuvedeny".
void TestClaudeReasonBlockedPath() {
  TEST("claude dovod povolenia: blocked_path bez typu je veta s cestou");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  const proto::Json record = proto::Json::parse(R"J(
    {"type":"control_request","request_id":"r1","request":{
      "subtype":"can_use_tool","tool_name":"Bash","display_name":"Bash",
      "input":{"command":"echo hello > hello.txt"},
      "description":"Create a file with content",
      "permission_suggestions":[{"type":"addRules",
        "rules":[{"toolName":"Bash","ruleContent":"echo hello *"}],
        "behavior":"allow","destination":"localSettings"},
        {"type":"addDirectories","directories":["C:\\b\\perm-probe\\bash"],
        "destination":"session"}],
      "blocked_path":"C:\\b\\perm-probe\\bash\\hello.txt",
      "tool_use_id":"t1"}})J");
  proto::PermissionRequest request;
  CHECK(proto::ParsePermissionRequest(record, &request));
  CHECK_EQ(request.blockedPath, std::string("C:\\b\\perm-probe\\bash\\hello.txt"));
  CHECK(request.decisionReasonType.empty());
  CHECK_EQ(proto::ReasonSentence(request.decisionReasonType,
                                 request.blockedPath),
           std::string("zápis, ktorý vyžaduje schválenie: "
                       "C:\\b\\perm-probe\\bash\\hello.txt"));
  // S typom ide cesta za nasu vetu; bez oboch zostane prazdno a dialog
  // povie "neuvedeny".
  CHECK_EQ(proto::ReasonSentence("rule", "C:\\a.txt"),
           std::string("pravidlo v nastaveniach alebo hook (rule); "
                       "zápis, ktorý vyžaduje schválenie: C:\\a.txt"));
  CHECK_EQ(proto::ReasonSentence("other", ""),
           std::string("volanie vyžaduje schválenie (other)"));
  CHECK(proto::ReasonSentence("", "").empty());
  CHECK_EQ(proto::ReasonSentence("novy", ""), std::string("novy"));
}

// Tvar doslova zo sondy asis (17. 10. 2026, claude-gui-lkk.29): navrhy
// poslane nezmenene, CLI samo zapisalo addRules do .claude/settings.local.json,
// addDirectories so session nie.  Appka nic nezapisuje, len neprepise destination.
void TestClaudeProjectPermissions() {
  TEST("claude povolenie v projekte: navrhy CLI nezmenene, len localSettings");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  using V = std::vector<std::string>;
  const proto::Json mixed = proto::Json::parse(R"J([{"type":"addRules",
      "rules":[{"toolName":"Bash","ruleContent":"echo hello *"}],
      "behavior":"allow","destination":"localSettings"},
      {"type":"addDirectories","directories":["C:\\b\\perm-probe\\asis"],
       "destination":"session"}])J");
  CHECK_EQ(proto::ProjectPermissions(mixed), mixed);
  CHECK_EQ(proto::ProjectScope(mixed),
           (V{"každý príkaz, ktorý začína echo hello",
              "prístup do priečinka C:\\b\\perm-probe\\asis (len na túto "
              "session)"}));

  // Len session (Write navrhuje acceptEdits): do projektu nie je co dat.
  CHECK(proto::ProjectPermissions(proto::Json::parse(
            R"J([{"type":"setMode","mode":"acceptEdits",
                  "destination":"session"}])J"))
            .is_null());
  // Iny subor nez lokalne nastavenia projektu: tlacidlo by klamalo.
  for (const char* other : {"userSettings", "projectSettings", ""}) {
    proto::Json suggestions = mixed;
    suggestions[1]["destination"] = other;
    CHECK(proto::ProjectPermissions(suggestions).is_null());
  }
  CHECK(proto::ProjectPermissions(nullptr).is_null());
  CHECK(proto::ProjectScope(nullptr).empty());
}

// Tvary doslova zo sondy (CLI 2.1.288 a 2.1.294, claude-gui-lkk.61 a .62).
// Retazec s ';' prisiel ako jeden navrh s pravidlom pre kazdu cast -- dialog
// to musi povedat, lebo povolena cast potom prejde aj sama.
void TestClaudeSessionScope() {
  TEST("claude rozsah povolenia na session: riadok na pravidlo, mod, domenu");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  using V = std::vector<std::string>;
  CHECK_EQ(proto::SessionScope(proto::Json::parse(R"J([{"type":"addRules",
      "rules":[{"toolName":"Bash","ruleContent":"ping -n 1 127.0.0.1"},
               {"toolName":"Bash","ruleContent":"tracert -h 1 -w 100 127.0.0.1"}],
      "behavior":"allow","destination":"localSettings"}])J")),
           (V{"príkaz ping -n 1 127.0.0.1",
              "príkaz tracert -h 1 -w 100 127.0.0.1"}));
  CHECK_EQ(proto::SessionScope(proto::Json::parse(R"J([{"type":"addRules",
      "rules":[{"toolName":"Bash","ruleContent":"echo hello *"}],
      "behavior":"allow","destination":"localSettings"},
      {"type":"addDirectories","directories":["C:\\b\\perm-probe\\bash"],
       "destination":"session"}])J")),
           (V{"každý príkaz, ktorý začína echo hello",
              "prístup do priečinka C:\\b\\perm-probe\\bash"}));
  CHECK_EQ(proto::SessionScope(proto::Json::parse(
               R"J([{"type":"setMode","mode":"acceptEdits",
                     "destination":"session"}])J")),
           (V{"režim automatické úpravy: súbory mení sám, na príkazy sa "
              "pýta"}));
  CHECK_EQ(proto::SessionScope(proto::Json::parse(R"J([{"type":"addRules",
      "destination":"localSettings","behavior":"allow",
      "rules":[{"toolName":"WebFetch","ruleContent":"domain:example.com"}]}])J")),
           (V{"stránky z domény example.com"}));
  CHECK_EQ(proto::SessionScope(proto::Json::parse(R"J([{"type":"addRules",
      "rules":[{"toolName":"mcp__x__y"}],"behavior":"allow"}])J")),
           (V{"celý nástroj mcp__x__y, s akýmikoľvek argumentmi"}));
  CHECK(proto::SessionScope(nullptr).empty());
}

// Nie fixtura: computer use sa na tento stroj bez Codex Desktop nedostane.
// Tvary su doslova zo sondy s nahradnym MCP serverom
// (tools/probe_computer_use.py, 6. 10. 2026, claude-gui-lkk.44.12).
void TestCodexElicitation() {
  TEST("codex elicitacia: ano/nie je povolenie, formular s polami nie");
  const proto::Json codexAsks = proto::Json::parse(
      R"({"threadId":"t","turnId":"u","serverName":"fakecu","mode":"form",
          "_meta":{"codex_approval_kind":"mcp_tool_call",
                   "persist":["session","always"],
                   "tool_description":"Computer use: open a desktop application.",
                   "tool_params":{"app":"Notepad"},
                   "tool_params_display":[{"name":"app","value":"Notepad",
                                           "display_name":"app"}]},
          "message":"Allow the fakecu MCP server to run tool \"open_app\"?",
          "requestedSchema":{"type":"object","properties":{}}})");
  agent::PermissionRequest request;
  CHECK(proto::codex::ElicitationPermission(codexAsks, &request));
  CHECK_EQ(request.call.name, std::string("fakecu"));
  CHECK_EQ(request.call.fields.size(), size_t{1});
  if (!request.call.fields.empty()) {
    CHECK_EQ(request.call.fields[0].name, std::string("app"));
    CHECK_EQ(request.call.fields[0].value, std::string("Notepad"));
  }
  CHECK_EQ(request.reason,
           std::string("Allow the fakecu MCP server to run tool \"open_app\"?"));
  CHECK(!request.description.empty());
  // Codex ponuka "session" aj "always"; "always" by zapisalo do config.toml.
  CHECK(request.offered ==
        (std::vector<agent::Verdict>{agent::Verdict::Allow,
                                     agent::Verdict::AllowForSession,
                                     agent::Verdict::Deny}));
  // "session" pokryje ten isty nastroj s inymi argumentmi, iny nastroj
  // servera sa pyta znova (tools/probe_codex_scope.py, 10. 10. 2026).
  i18n::SetLanguage(i18n::Lang::kSlovak);
  CHECK(request.sessionScope ==
        (std::vector<std::string>{
            "nástroj open_app servera fakecu, s akýmikoľvek argumentmi"}));
  proto::Json reworded = codexAsks;
  reworded["message"] = "Run open_app?";
  CHECK(proto::codex::ElicitationPermission(reworded, &request));
  CHECK(request.sessionScope.empty());

  // Otazka samotneho pluginu: _meta null, ziadne argumenty.  Prave tuto
  // appka odmietala a plugin z toho hlasil "not approved".
  const proto::Json pluginAsks = proto::Json::parse(
      R"({"threadId":"t","turnId":"u","serverName":"fakecu","mode":"form",
          "_meta":null,"message":"Allow Codex to use Notepad?",
          "requestedSchema":{"type":"object","properties":{}}})");
  CHECK(proto::codex::ElicitationPermission(pluginAsks, &request));
  CHECK_EQ(request.reason, std::string("Allow Codex to use Notepad?"));
  CHECK(request.call.fields.empty());
  CHECK(request.offered == (std::vector<agent::Verdict>{agent::Verdict::Allow,
                                                        agent::Verdict::Deny}));
  CHECK(request.sessionScope.empty());
  // Oba dialogy su o tom istom serveri; titulok musi povedat, kto sa pyta
  // (claude-gui-lkk.44.14).
  CHECK_EQ(request.title, std::string("otázka servera fakecu"));
  CHECK(proto::codex::ElicitationPermission(codexAsks, &request));
  CHECK(request.title.empty());

  // Zamietnutie prveho dialogu: vysledok po anglicky od Codexu, prepis ho
  // povie ako kazde ine zamietnutie.
  const agent::ToolResult rejected =
      proto::codex::ToolResultFromItem(proto::Json::parse(
          R"({"type":"mcpToolCall","id":"x","server":"fakecu",
              "tool":"open_app","status":"failed","result":null,
              "error":{"message":"user rejected MCP tool call"}})"));
  CHECK(rejected.isError);
  CHECK_EQ(rejected.text, std::string("zamietnuté"));

  proto::Json form = pluginAsks;
  form["requestedSchema"]["properties"] = {{"name", {{"type", "string"}}}};
  CHECK(!proto::codex::ElicitationPermission(form, &request));
  const proto::Json url = proto::Json::parse(
      R"({"threadId":"t","turnId":null,"serverName":"s","mode":"url",
          "_meta":null,"message":"Sign in","url":"https://example.com",
          "elicitationId":"e"})");
  CHECK(!proto::codex::ElicitationPermission(url, &request));

  CHECK_EQ(proto::codex::MakeElicitationAnswer(agent::Verdict::Allow),
           proto::Json::parse(R"({"action":"accept","content":{},"_meta":null})"));
  CHECK_EQ(
      proto::codex::MakeElicitationAnswer(agent::Verdict::AllowForSession),
      proto::Json::parse(
          R"({"action":"accept","content":{},"_meta":{"persist":"session"}})"));
  CHECK_EQ(proto::codex::MakeElicitationAnswer(agent::Verdict::Deny),
           proto::Json::parse(
               R"({"action":"decline","content":null,"_meta":null})"));
  // "always" zapise config.toml pre vsetky projekty, a pre server z -c nic
  // (tools/probe_codex_persist.py): neponuka sa a odpoved je obycajne accept.
  CHECK_EQ(
      proto::codex::MakeElicitationAnswer(agent::Verdict::AllowEverywhere),
      proto::Json::parse(R"({"action":"accept","content":{},"_meta":null})"));
}

// availableDecisions doslova zo sondy (tools/probe_codex_persist.py,
// 5. 11. 2026, codex 0.166.0).  Pravidlo ide do CODEX_HOME/rules/default.rules
// bez projektu, preto vlastne tlacidlo (claude-gui-lkk.82).
void TestCodexExecpolicyAmendment() {
  TEST("codex: natrvalo vo vsetkych projektoch je pravidlo prefixu prikazu");
  const proto::Json available = proto::Json::parse(
      R"(["accept",
          {"acceptWithExecpolicyAmendment":
             {"execpolicy_amendment":["git","checkout","-b","alpha"]}},
          "cancel"])");
  const proto::Json amendment = proto::codex::ExecpolicyAmendment(available);
  CHECK_EQ(amendment,
           proto::Json::parse(R"(["git","checkout","-b","alpha"])"));
  CHECK(proto::codex::ExecpolicyAmendment(
            proto::Json::parse(R"(["accept","acceptForSession","cancel"])"))
            .is_null());
  CHECK(proto::codex::ExecpolicyAmendment(nullptr).is_null());

  i18n::SetLanguage(i18n::Lang::kSlovak);
  CHECK(proto::codex::AmendmentScope(amendment) ==
        (std::vector<std::string>{
            "každý príkaz, ktorý začína git checkout -b alpha"}));
  CHECK(proto::codex::AmendmentScope(nullptr).empty());

  // Odpoved, ktoru Codex prijal; vnutorny kluc je snake_case.
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::AllowEverywhere,
                                              amendment),
           proto::Json::parse(
               R"({"acceptWithExecpolicyAmendment":
                     {"execpolicy_amendment":["git","checkout","-b","alpha"]}})"));
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::AllowEverywhere,
                                              nullptr),
           proto::Json("accept"));
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::Allow, amendment),
           proto::Json("accept"));
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::AllowForSession,
                                              nullptr),
           proto::Json("acceptForSession"));
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::Deny, nullptr),
           proto::Json("decline"));
  CHECK_EQ(proto::codex::MakeApprovalDecision(agent::Verdict::Abort, nullptr),
           proto::Json("cancel"));
}

// Schema je doslova zo sondy (tools/probe_elicit_form.py, 27. 10. 2026),
// kluce v properties abecedne, ako ich Codex klientovi doruci.
void TestElicitationForm() {
  TEST("elicitacia formularom: polia, odpoved s typmi, prepis");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  const proto::Json params = proto::Json::parse(R"({"threadId":"t",
      "turnId":"u","serverName":"fakeel","mode":"form","_meta":null,
      "message":"CASE valid: please fill the form",
      "requestedSchema":{"type":"object","properties":{
        "age":{"type":"integer","title":"Age","minimum":0,"maximum":120},
        "color":{"type":"string","title":"Color",
                 "enum":["red","green","blue"],"default":"green"},
        "email":{"type":"string","title":"E-mail","format":"email"},
        "legacy":{"type":"string","title":"Legacy","enum":["a","b"],
                  "enumNames":["Option A","Option B"]},
        "name":{"type":"string","title":"Name","description":"Your name",
                "minLength":2,"maxLength":20,"default":"Jan"},
        "ratio":{"type":"number","title":"Ratio","minimum":0.5,
                 "maximum":9.5,"default":1.5},
        "size":{"type":"string","title":"Size","oneOf":[
          {"const":"s","title":"Small"},{"const":"m","title":"Medium"},
          {"const":"l","title":"Large"}]},
        "subscribe":{"type":"boolean","title":"Subscribe","default":true},
        "tags":{"type":"array","title":"Tags","minItems":1,"maxItems":2,
                "items":{"type":"string","enum":["x","y","z"]},
                "default":["x"]}},
      "required":["name","age","color"]}})");
  agent::FormRequest request;
  CHECK(proto::codex::ElicitationForm(params, &request));
  CHECK_EQ(request.server, std::string("fakeel"));
  CHECK_EQ(request.message, std::string("CASE valid: please fill the form"));
  CHECK(request.url.empty());
  // Povinne najprv, potom zvysok, oboje podla mena.
  std::vector<std::string> names;
  for (const agent::FormField& field : request.fields) {
    names.push_back(field.name);
  }
  CHECK(names == (std::vector<std::string>{"age", "color", "name", "email",
                                           "legacy", "ratio", "size",
                                           "subscribe", "tags"}));
  if (names.size() == 9) {
    const auto& f = request.fields;
    CHECK(f[0].type == agent::FieldType::Integer && f[0].required);
    CHECK(f[0].minimum == 0.0 && f[0].maximum == 120.0);
    CHECK(f[1].type == agent::FieldType::Choice && f[1].required);
    CHECK_EQ(f[1].options.size(), size_t{3});
    CHECK(f[1].defaults == std::vector<std::string>{"green"});
    CHECK(f[2].type == agent::FieldType::Text);
    CHECK(f[2].minLength == 2 && f[2].maxLength == 20);
    CHECK_EQ(f[2].description, std::string("Your name"));
    CHECK(f[3].type == agent::FieldType::Text && !f[3].required);
    CHECK_EQ(f[3].format, std::string("email"));
    CHECK_EQ(f[4].options.size(), size_t{2});
    if (f[4].options.size() == 2) {
      CHECK_EQ(f[4].options[1].value, std::string("b"));
      CHECK_EQ(f[4].options[1].label, std::string("Option B"));
    }
    CHECK(f[5].type == agent::FieldType::Number);
    CHECK(f[5].defaults == std::vector<std::string>{"1.5"});
    CHECK(f[6].type == agent::FieldType::Choice);
    if (f[6].options.size() == 3) {
      CHECK_EQ(f[6].options[1].value, std::string("m"));
      CHECK_EQ(f[6].options[1].label, std::string("Medium"));
    }
    CHECK(f[7].type == agent::FieldType::Boolean);
    CHECK(f[7].defaults == std::vector<std::string>{"true"});
    CHECK(f[8].type == agent::FieldType::Choices);
    CHECK(f[8].minItems == 1 && f[8].maxItems == 2);
    CHECK_EQ(f[8].options.size(), size_t{3});
    CHECK(f[8].defaults == std::vector<std::string>{"x"});
  }

  // Odpoved VALID zo sondy: typy JSON podla pola; prazdne pole sa vynecha.
  agent::FormAnswer answer;
  answer.action = agent::FormAnswer::Action::Accept;
  answer.values = {{"5"}, {"blue"}, {"Peter"}, {"p@example.com"}, {"b"},
                   {"2.25"}, {}, {"false"}, {"x", "z"}};
  CHECK_EQ(proto::codex::MakeFormAnswer(request, answer),
           proto::Json::parse(R"({"action":"accept","content":{"age":5,
               "color":"blue","name":"Peter","email":"p@example.com",
               "legacy":"b","ratio":2.25,"subscribe":false,
               "tags":["x","z"]},"_meta":null})"));
  // Cislo, ktore sa neda precitat, ide ako text: dialog ho uz odmietol.
  answer.values[0] = {"five"};
  CHECK_EQ(proto::codex::MakeFormAnswer(request, answer)["content"]["age"],
           proto::Json("five"));
  answer.values[0] = {"5"};
  CHECK_EQ(proto::FormResult("c", request, answer).text,
           std::string("Age: 5\nColor: blue\nName: Peter\n"
                       "E-mail: p@example.com\nLegacy: Option B\n"
                       "Ratio: 2.25\nSubscribe: nie\nTags: x, z"));
  answer.values.assign(9, {});
  CHECK_EQ(proto::FormResult("c", request, answer).text,
           std::string("odoslané bez hodnôt"));

  agent::FormAnswer declined;
  declined.action = agent::FormAnswer::Action::Decline;
  CHECK_EQ(proto::codex::MakeFormAnswer(request, declined),
           proto::Json::parse(
               R"({"action":"decline","content":null,"_meta":null})"));
  const agent::ToolResult no = proto::FormResult("c", request, declined);
  CHECK(no.isError);
  CHECK_EQ(no.text, std::string("zamietnuté"));
  agent::FormAnswer cancelled;
  CHECK(cancelled.action == agent::FormAnswer::Action::Cancel);
  CHECK_EQ(proto::codex::MakeFormAnswer(request, cancelled),
           proto::Json::parse(
               R"({"action":"cancel","content":null,"_meta":null})"));

  const agent::ToolCall call = proto::FormCall(request, "el-1");
  CHECK_EQ(call.id, std::string("el-1"));
  CHECK_EQ(call.name, std::string("fakeel"));
  CHECK_EQ(call.fields.size(), size_t{10});

  // Rezim url: ziadne polia, accept bez obsahu.
  const proto::Json url = proto::Json::parse(
      R"({"threadId":"t","turnId":"u","serverName":"fakeel","mode":"url",
          "_meta":null,"message":"CASE accept: open the page",
          "url":"https://example.com/auth?case=accept",
          "elicitationId":"el-accept"})");
  CHECK(proto::codex::ElicitationForm(url, &request));
  CHECK_EQ(request.url, std::string("https://example.com/auth?case=accept"));
  CHECK(request.fields.empty());
  agent::FormAnswer opened;
  opened.action = agent::FormAnswer::Action::Accept;
  CHECK_EQ(proto::codex::MakeFormAnswer(request, opened),
           proto::Json::parse(
               R"({"action":"accept","content":null,"_meta":null})"));
  CHECK_EQ(proto::FormResult("c", request, opened).text,
           std::string("odkaz otvorený"));

  // Ano/nie patri dialogu povolenia, openai/form nedeklarujeme.
  proto::Json empty = params;
  empty["requestedSchema"]["properties"] = proto::Json::object();
  CHECK(!proto::codex::ElicitationForm(empty, &request));
  proto::Json openai = params;
  openai["mode"] = "openai/form";
  CHECK(!proto::codex::ElicitationForm(openai, &request));
}

// Tvar zo sondy (tools/probe_claude_elicit.notes.md, 5. 11. 2026, CLI
// 2.1.314): obal control_request, poradie servera zachovane aj v
// property_order.  Tu sa property_order schvalne lisi od poradia v schema,
// aby bolo vidiet, ze rozhoduje ono.
void TestClaudeElicitation() {
  TEST("elicitacia v Claude: poradie servera, obal odpovede");
  const proto::Json record = proto::Json::parse(R"({"type":"control_request",
      "request_id":"r-1","request":{"subtype":"elicitation",
      "mcp_server_name":"fakeel","message":"CASE valid: please fill the form",
      "mode":"form","requested_schema":{"type":"object","properties":{
        "name":{"type":"string","title":"Name"},
        "age":{"type":"integer","title":"Age"},
        "tags":{"type":"array","items":{"type":"string","enum":["x","y"]}},
        "subscribe":{"type":"boolean"}},
      "required":["age"]},
      "property_order":["subscribe","name","ghost","age"]}})");
  proto::ElicitationRequest request;
  CHECK(proto::ParseElicitation(record, &request));
  CHECK_EQ(request.requestId, std::string("r-1"));
  CHECK_EQ(request.form.server, std::string("fakeel"));
  CHECK_EQ(request.form.message,
           std::string("CASE valid: please fill the form"));
  // Najprv property_order (bez mena, ktore nie je vlastnost), potom zvysok
  // v poradi schema; povinne sa nepresuvaju.
  std::vector<std::string> names;
  for (const agent::FormField& field : request.form.fields) {
    names.push_back(field.name);
  }
  CHECK(names ==
        (std::vector<std::string>{"subscribe", "name", "age", "tags"}));
  if (names.size() == 4) CHECK(request.form.fields[2].required);

  // Bez property_order plati poradie v schema (ordered_json ho drzi).
  proto::Json plain = record;
  plain["request"].erase("property_order");
  CHECK(proto::ParseElicitation(plain, &request));
  names.clear();
  for (const agent::FormField& field : request.form.fields) {
    names.push_back(field.name);
  }
  CHECK(names ==
        (std::vector<std::string>{"name", "age", "tags", "subscribe"}));

  // Odpoved je obvykly obal success; server dostane presne vnutro.
  agent::FormAnswer answer;
  answer.action = agent::FormAnswer::Action::Accept;
  answer.values = {{"Peter"}, {"5"}, {"x", "y"}, {}};
  CHECK_EQ(proto::MakeElicitationAnswer("r-1", request.form, answer),
           proto::Json::parse(R"({"type":"control_response","response":{
               "subtype":"success","request_id":"r-1","response":{
               "action":"accept","content":{"name":"Peter","age":5,
               "tags":["x","y"]}}}})"));
  agent::FormAnswer declined;
  declined.action = agent::FormAnswer::Action::Decline;
  CHECK_EQ(proto::MakeElicitationAnswer("r-1", request.form,
                                        declined)["response"]["response"],
           proto::Json::parse(R"({"action":"decline"})"));
  CHECK_EQ(proto::MakeElicitationAnswer("r-1", request.form,
                                        agent::FormAnswer())["response"]
                                                            ["response"],
           proto::Json::parse(R"({"action":"cancel"})"));

  // Rezim url: accept bez content (server ho tak aj dostane).
  const proto::Json url = proto::Json::parse(R"({"type":"control_request",
      "request_id":"r-2","request":{"subtype":"elicitation",
      "mcp_server_name":"fakeel","message":"CASE accept: open the page",
      "mode":"url","url":"https://example.com/auth?case=accept",
      "elicitation_id":"el-url_accept"}})");
  CHECK(proto::ParseElicitation(url, &request));
  CHECK_EQ(request.form.url,
           std::string("https://example.com/auth?case=accept"));
  CHECK(request.form.fields.empty());
  agent::FormAnswer opened;
  opened.action = agent::FormAnswer::Action::Accept;
  CHECK_EQ(proto::MakeElicitationAnswer("r-2", request.form,
                                        opened)["response"]["response"],
           proto::Json::parse(R"({"action":"accept"})"));
  proto::Json noLink = url;
  noLink["request"].erase("url");
  CHECK(!proto::ParseElicitation(noLink, &request));

  // Formular bez poli je ano/nie, nie chyba: accept s prazdnym content.
  proto::Json empty = record;
  empty["request"]["requested_schema"]["properties"] = proto::Json::object();
  CHECK(proto::ParseElicitation(empty, &request));
  CHECK(request.form.fields.empty() && request.form.url.empty());
  CHECK_EQ(proto::MakeElicitationAnswer("r-1", request.form,
                                        opened)["response"]["response"],
           proto::Json::parse(R"({"action":"accept","content":{}})"));

  proto::Json other = record;
  other["request"]["mode"] = "openai/form";
  CHECK(!proto::ParseElicitation(other, &request));
  other["request"]["subtype"] = "can_use_tool";
  other["request"]["mode"] = "form";
  CHECK(!proto::ParseElicitation(other, &request));
}

// Formulare, ktore si server vypytal pocas volania, idu pred jeho vysledok,
// nie za nim (claude-gui-lkk.95).  Volanie, v ktorom formular vznikol, vie
// len adapter -- poziadavka nesie iba meno servera.
void TestFormBlocksSitInsideTheirCall() {
  TEST("formular MCP: vysledok volania az za formularmi, ktore vyvolalo");
  proto::Translator translator;
  model::Transcript transcript;
  std::string problem;
  transcript.AppendUserPrompt(L"zbieraj");
  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_C", "name": "mcp__fakeel__collect",
       "input": {}},
      {"type": "tool_use", "id": "toolu_D", "name": "Bash",
       "input": {"command": "ls"}}
    ]}
  })")));
  CHECK_EQ(translator.RunningCallOf("fakeel"), std::string("toolu_C"));
  CHECK_EQ(translator.RunningCallOf("fake"), std::string());

  agent::FormRequest form;
  form.server = "fakeel";
  form.message = "CASE valid";
  form.fields.resize(1);
  form.fields[0].name = "name";
  for (const char* id : {"elicitation-r-1", "elicitation-r-2"}) {
    const agent::ToolCall call = proto::FormCall(form, id);
    transcript.Append({agent::ToolCallStarted{
        call, "", translator.RunningCallOf(form.server)}});
    transcript.Append({agent::ToolCallFinished{
        proto::FormResult(call.id, form, agent::FormAnswer())}});
  }
  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "user",
    "message": {"content": [
      {"type": "tool_result", "tool_use_id": "toolu_C",
       "content": "done, 2 cases"}
    ]}
  })")));
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(translator.RunningCallOf("fakeel"), std::string());

  // prompt, C, D, formular 1 a jeho vysledok, formular 2, vysledok C.  D stoji
  // medzi: formulare prisli az po nom a vysledok C ich nepredbehne.
  std::vector<std::string> order;
  for (const model::Block& block : transcript.blocks()) {
    order.push_back(block.toolUseId);
  }
  CHECK(order == (std::vector<std::string>{
                     "", "toolu_C", "toolu_D", "elicitation-r-1",
                     "elicitation-r-1", "elicitation-r-2", "elicitation-r-2",
                     "toolu_C"}));
  CHECK(transcript.blocks().back().kind == model::BlockKind::ToolResult);

  // Dve bezace volania toho isteho servera: nevie sa ktore, takze ziadne.
  transcript.Append(translator.Translate(proto::Json::parse(R"({
    "type": "assistant",
    "message": {"content": [
      {"type": "tool_use", "id": "toolu_E", "name": "mcp__fakeel__collect",
       "input": {}},
      {"type": "tool_use", "id": "toolu_F", "name": "mcp__fakeel__collect",
       "input": {}}
    ]}
  })")));
  CHECK_EQ(translator.RunningCallOf("fakeel"), std::string());

  // Codex: bezaci mcpToolCall z item/started, s polom server.
  proto::codex::Translator codex;
  codex.Translate(proto::Json::parse(R"({"method":"item/started","params":{
      "item":{"type":"mcpToolCall","id":"exec-1","server":"fakeel",
              "tool":"collect","status":"inProgress","arguments":{}}}})"));
  CHECK_EQ(codex.RunningCallOf("fakeel"), std::string("exec-1"));
  CHECK_EQ(codex.RunningCallOf("other"), std::string());
  codex.Translate(proto::Json::parse(R"({"method":"item/completed","params":{
      "item":{"type":"mcpToolCall","id":"exec-1","server":"fakeel",
              "tool":"collect","status":"completed","arguments":{},
              "result":{"content":[]}}}})"));
  CHECK_EQ(codex.RunningCallOf("fakeel"), std::string());
}

// Codex nevaliduje nic (tools/probe_elicit_form.notes.md, pripad C), takze
// co tu prejde, dostane server.
void TestCheckFormField() {
  TEST("kontrola hodnoty formulara pred odoslanim");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  using V = std::vector<std::string>;
  const auto ok = [](const agent::FormField& f, const V& v) {
    return model::CheckFormField(f, v).empty();
  };

  agent::FormField name;
  name.type = agent::FieldType::Text;
  name.minLength = 2;
  name.maxLength = 4;
  CHECK(ok(name, {}));
  CHECK(ok(name, {""}));
  name.required = true;
  CHECK_EQ(model::CheckFormField(name, {""}), std::string("Pole je povinné."));
  CHECK_EQ(model::CheckFormField(name, {}), std::string("Pole je povinné."));
  CHECK_EQ(model::CheckFormField(name, {"P"}),
           std::string("Počet znakov: najmenej 2."));
  // Znaky, nie bajty UTF-8: "ťťťť" su styri znaky a osem bajtov.
  CHECK(ok(name, {"ťťťť"}));
  CHECK(!ok(name, {"ťťťťť"}));

  agent::FormField email;
  email.format = "email";
  CHECK(ok(email, {"p@example.com"}));
  for (const char* bad : {"p", "@example.com", "p@example", "p@ex.com.",
                          "p q@example.com", "p@@example.com"}) {
    CHECK(!ok(email, {bad}));
  }
  agent::FormField uri;
  uri.format = "uri";
  CHECK(ok(uri, {"https://example.com"}));
  CHECK(ok(uri, {"mailto:a@b.c"}));
  CHECK(!ok(uri, {"example.com"}));
  CHECK(!ok(uri, {"https:"}));
  CHECK(!ok(uri, {"1http://x"}));
  agent::FormField date;
  date.format = "date";
  CHECK(ok(date, {"2026-10-27"}));
  CHECK(ok(date, {"2024-02-29"}));
  CHECK(!ok(date, {"2026-02-29"}));
  CHECK(!ok(date, {"2026-13-01"}));
  CHECK(!ok(date, {"27.10.2026"}));
  CHECK(!ok(date, {"2026-10-27T10:00:00Z"}));
  agent::FormField when;
  when.format = "date-time";
  CHECK(ok(when, {"2026-10-27T14:30:00Z"}));
  CHECK(ok(when, {"2026-10-27T14:30:00.25+01:00"}));
  CHECK(!ok(when, {"2026-10-27T14:30:00"}));
  CHECK(!ok(when, {"2026-10-27 14:30:00Z"}));
  CHECK(!ok(when, {"2026-10-27T24:00:00Z"}));

  agent::FormField age;
  age.type = agent::FieldType::Integer;
  age.minimum = 0;
  age.maximum = 120;
  CHECK(ok(age, {"5"}));
  CHECK(ok(age, {"-0"}));
  CHECK_EQ(model::CheckFormField(age, {"five"}),
           std::string("Zadajte celé číslo."));
  CHECK_EQ(model::CheckFormField(age, {"5.5"}),
           std::string("Zadajte celé číslo."));
  CHECK_EQ(model::CheckFormField(age, {"500"}),
           std::string("Najväčšia dovolená hodnota je 120."));
  CHECK(!ok(age, {" 5"}));
  agent::FormField ratio;
  ratio.type = agent::FieldType::Number;
  ratio.minimum = 0.5;
  CHECK(ok(ratio, {"2.25"}));
  CHECK(ok(ratio, {"1e2"}));
  CHECK_EQ(model::CheckFormField(ratio, {"2,25"}),
           std::string("Zadajte číslo, desatinné s bodkou, napríklad 2.5."));
  CHECK(!ok(ratio, {"inf"}));
  CHECK(!ok(ratio, {"nan"}));
  CHECK_EQ(model::CheckFormField(ratio, {"0.25"}),
           std::string("Najmenšia dovolená hodnota je 0.5."));

  agent::FormField subscribe;
  subscribe.type = agent::FieldType::Boolean;
  CHECK(ok(subscribe, {"false"}));
  CHECK(!ok(subscribe, {"ano"}));

  agent::FormField size;
  size.type = agent::FieldType::Choice;
  size.options = {{"s", "Small"}, {"m", "Medium"}};
  CHECK(ok(size, {"m"}));
  CHECK_EQ(model::CheckFormField(size, {"Medium"}),
           std::string("Vyberte jednu z ponúknutých možností."));

  agent::FormField tags;
  tags.type = agent::FieldType::Choices;
  tags.options = {{"x", "x"}, {"y", "y"}, {"z", "z"}};
  tags.minItems = 1;
  tags.maxItems = 2;
  CHECK(ok(tags, {}));
  CHECK(ok(tags, {"x", "z"}));
  CHECK_EQ(model::CheckFormField(tags, {"x", "y", "z"}),
           std::string("Počet vybraných možností: najviac 2."));
  CHECK(!ok(tags, {"x", "w"}));
  tags.minItems = 2;
  CHECK_EQ(model::CheckFormField(tags, {"x"}),
           std::string("Počet vybraných možností: najmenej 2."));
  tags.required = true;
  CHECK(!ok(tags, {}));

  // Pravidla vopred su tie iste vety, ktorymi kontrola odmieta.
  CHECK(model::FormFieldRules(size).empty());
  CHECK(model::FormFieldRules(age) ==
        (V{"Zadajte celé číslo.", "Najmenšia dovolená hodnota je 0.",
           "Najväčšia dovolená hodnota je 120."}));
  CHECK(model::FormFieldRules(name) ==
        (V{"Pole je povinné.", "Počet znakov: najmenej 2.",
           "Počet znakov: najviac 4."}));
  CHECK(model::FormFieldRules(email) ==
        (V{"Zadajte e-mailovú adresu, napríklad meno@example.com."}));
}

// acceptForSession na upravu suborov pokryje dalsie upravy prave suborov
// patchu, vsetkych, aj v dalsom tahu; iny subor v tom istom priecinku sa
// pyta znova (tools/probe_codex_scope.py, rezimy file a multi, 10. 10. 2026).
// Ziadost cesty nenesie, su len v changes polozky z item/started.
void TestCodexFileChangeScope() {
  TEST("codex rozsah povolenia na session pri uprave suborov");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  using V = std::vector<std::string>;
  CHECK_EQ(proto::codex::FileChangeScope(proto::Json::parse(
               R"J({"type":"fileChange","id":"i","status":"inProgress",
                   "changes":[{"path":"C:\\b\\scope\\a.txt",
                               "kind":{"type":"update","move_path":null},
                               "diff":"@@ -1 +1 @@\n-a\n+b\n"}]})J")),
           (V{"ďalšie úpravy súboru C:\\b\\scope\\a.txt"}));
  // Tvar doslova zo sondy (scope-multi.log); cesta s ciarkou sa nerozpadne.
  CHECK_EQ(proto::codex::FileChangeScope(proto::Json::parse(
               R"J({"type":"fileChange","id":"i","status":"inProgress",
                   "changes":[
      {"path":"C:\\b\\codex-probe\\scope-repo\\a.txt","kind":{"type":"add"},"diff":"hello\n"},
      {"path":"C:\\b\\codex-probe\\scope-repo\\b, c.txt","kind":{"type":"add"},"diff":"hello\n"},
      {"path":"C:\\b\\codex-probe\\scope-repo\\sub\\c.txt","kind":{"type":"add"},"diff":"hello\n"}]})J")),
           (V{"ďalšie úpravy súboru C:\\b\\codex-probe\\scope-repo\\a.txt",
              "ďalšie úpravy súboru C:\\b\\codex-probe\\scope-repo\\b, c.txt",
              "ďalšie úpravy súboru C:\\b\\codex-probe\\scope-repo\\sub\\c.txt"}));
  // Neohlasena polozka: appka ju sklada zo ziadosti, ktora cesty nenesie.
  CHECK(proto::codex::FileChangeScope(proto::Json::parse(
            R"({"type":"fileChange","id":"i","threadId":"t","turnId":"u",
                "startedAtMs":1,"reason":null,"grantRoot":null})"))
            .empty());
}

// Nie fixtura: zamietnutie recenzentom sa da vyvolat len politikou
// recenzenta, ktora zamietne vsetko.  Tvary su skratene, ale doslova zo
// sondy (tools/probe_codex_never.py, never-review-deny-1.log, 7. 10. 2026).
void TestClaudeBackgroundTasks() {
  TEST("claude: background_tasks_changed je cely zoznam uloh na pozadi");
  proto::Translator translator;
  // Tvar z tools/probe_subagents.notes.md (scenar B), skrateny.
  auto events = translator.Translate(proto::Json::parse(
      R"({"type":"system","subtype":"background_tasks_changed","tasks":[
          {"task_id":"a1","run_id":"r","task_type":"local_agent",
           "subagent_type":"general-purpose","description":"agent 1"},
          {"task_id":"b2","task_type":"local_bash","description":"ping"}]})"));
  const auto changed = EventsOf<agent::BackgroundTasksChanged>(events);
  CHECK_EQ(changed.size(), size_t{1});
  if (!changed.empty() && changed[0].tasks.size() == 2) {
    CHECK_EQ(changed[0].tasks[0].id, std::string("a1"));
    CHECK(changed[0].tasks[0].kind == agent::TaskKind::Agent);
    CHECK_EQ(changed[0].tasks[0].description, std::string("agent 1"));
    CHECK(changed[0].tasks[1].kind == agent::TaskKind::Shell);
  } else {
    CHECK(false);
  }
  // Prazdny zoznam je udalost tiez: posledna uloha dobehla.
  events = translator.Translate(proto::Json::parse(
      R"({"type":"system","subtype":"background_tasks_changed","tasks":[]})"));
  const auto emptied = EventsOf<agent::BackgroundTasksChanged>(events);
  CHECK_EQ(emptied.size(), size_t{1});
  CHECK(!emptied.empty() && emptied[0].tasks.empty());
}

// Tvary zo sondy fg-bash (tools/probe_subagents.notes.md, 9. 10. 2026): CLI
// odpovie success {} aj vtedy, ked sa nic nepresunulo.
void TestClaudeBackgroundMoved() {
  TEST("claude: odpoved na background_tasks hovori, ci sa nieco presunulo");
  proto::Translator translator;
  const char* answer =
      R"({"type":"control_response","response":{"subtype":"success",
          "request_id":"bg-7","response":{}}})";
  // Priskoro: ziadny task_updated pred odpovedou.
  auto moved = EventsOf<agent::BackgroundMoved>(
      translator.Translate(proto::Json::parse(answer)));
  CHECK_EQ(moved.size(), size_t{1});
  CHECK(!moved.empty() && !moved[0].moved);

  translator.Translate(proto::Json::parse(
      R"({"type":"system","subtype":"task_updated","task_id":"b1",
          "patch":{"is_backgrounded":true}})"));
  moved = EventsOf<agent::BackgroundMoved>(
      translator.Translate(proto::Json::parse(answer)));
  CHECK_EQ(moved.size(), size_t{1});
  CHECK(!moved.empty() && moved[0].moved);

  // Presun sa nepocita dvakrat: dalsie Ctrl+B uz nic nepresunulo.
  moved = EventsOf<agent::BackgroundMoved>(
      translator.Translate(proto::Json::parse(answer)));
  CHECK(!moved.empty() && !moved[0].moved);

  // task_updated s inou zmenou (ukoncenie) nie je presun.
  translator.Translate(proto::Json::parse(
      R"({"type":"system","subtype":"task_updated","task_id":"b1",
          "patch":{"status":"killed"}})"));
  moved = EventsOf<agent::BackgroundMoved>(
      translator.Translate(proto::Json::parse(answer)));
  CHECK(!moved.empty() && !moved[0].moved);

  // Odpoved na inu ziadost (stop_task) nie je odpoved na Ctrl+B.
  CHECK(EventsOf<agent::BackgroundMoved>(
            translator.Translate(proto::Json::parse(
                R"({"type":"control_response","response":{"subtype":"success",
                    "request_id":"task-3","response":{}}})")))
            .empty());
}

// Interrupt nezastavi prikaz na pozadi (sonda bg-bash, 9. 10. 2026), preto si
// Session z kazdeho zoznamu berie id prikazov.
void TestClaudeShellTaskIds() {
  TEST("claude: id prikazov na pozadi pre StopAllTasks");
  const auto ids = proto::ShellTaskIds(proto::Json::parse(
      R"({"type":"system","subtype":"background_tasks_changed","tasks":[
          {"task_id":"a1","task_type":"local_agent","description":"agent"},
          {"task_id":"b2","task_type":"local_bash","description":"ping"},
          {"task_id":"b3","task_type":"local_bash","description":"ping 2"}]})"));
  CHECK_EQ(ids.size(), size_t{2});
  CHECK(ids.size() == 2 && ids[0] == "b2" && ids[1] == "b3");
  CHECK(proto::ShellTaskIds(proto::Json::parse(
            R"({"type":"system","subtype":"background_tasks_changed","tasks":[]})"))
            .empty());
  CHECK(proto::ShellTaskIds(proto::Json::parse(
            R"({"type":"system","subtype":"task_updated","tasks":[
                {"task_id":"b2","task_type":"local_bash"}]})"))
            .empty());
}

void TestCodexBackgroundTasks() {
  TEST("codex: zoznam uloh na pozadi si adapter vedie sam");
  proto::codex::Translator translator;
  translator.SetThread("main");
  std::vector<agent::BackgroundTasksChanged> lists;
  std::vector<agent::Event> all;
  auto feed = [&](const char* line) {
    for (agent::Event& event : translator.Translate(proto::Json::parse(line))) {
      if (auto* changed = std::get_if<agent::BackgroundTasksChanged>(&event)) {
        lists.push_back(*changed);
      }
      all.push_back(std::move(event));
    }
  };
  const char* spawn1 =
      R"({"method":"item/started","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"call_1","kind":"started",
          "agentThreadId":"sub1","agentPath":"/root/agent_1"}}})";
  feed(spawn1);
  // Ta ista polozka hned v item/completed -- zoznam sa nemeni.
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"call_1","kind":"started",
          "agentThreadId":"sub1","agentPath":"/root/agent_1"}}})");
  feed(R"({"method":"item/started","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"call_2","kind":"started",
          "agentThreadId":"sub2","agentPath":"/root/agent_2"}}})");
  CHECK_EQ(lists.size(), size_t{2});
  if (lists.size() == 2) {
    CHECK_EQ(lists[1].tasks.size(), size_t{2});
    CHECK_EQ(lists[1].tasks[0].description, std::string("agent_1"));
    CHECK(lists[1].tasks[0].kind == agent::TaskKind::Agent);
  }

  // Tahy subagenta nie su nase: ani zaciatok, ani koniec, ani tokeny.
  feed(R"({"method":"turn/started","params":{"threadId":"sub1",
          "turn":{"id":"st1"}}})");
  feed(R"({"method":"thread/tokenUsage/updated","params":{"threadId":"sub1",
          "tokenUsage":{"last":{"totalTokens":5},"total":{}}}})");
  feed(R"({"method":"turn/completed","params":{"threadId":"sub1",
          "turn":{"id":"st1","status":"completed"}}})");
  CHECK_EQ(CountOf<agent::TurnStarted>(all), size_t{0});
  CHECK_EQ(CountOf<agent::TurnEnded>(all), size_t{0});
  CHECK_EQ(CountOf<agent::ContextUsed>(all), size_t{0});
  CHECK_EQ(lists.size(), size_t{2});

  // Dobehnuty subagent: completed na hlavnom vlakne.
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"subagent-completed-st1",
          "kind":"completed","agentThreadId":"sub1",
          "agentPath":"/root/agent_1"}}})");
  CHECK_EQ(lists.size(), size_t{3});
  if (lists.size() == 3) CHECK_EQ(lists[2].tasks.size(), size_t{1});
  // Prerusenie nasim turn/interrupt: hlavne vlakno nepovie nic, len jeho
  // vlastny turn/completed (spawn-kill).
  feed(R"({"method":"turn/completed","params":{"threadId":"sub2",
          "turn":{"id":"st2","status":"interrupted"}}})");
  CHECK_EQ(lists.size(), size_t{4});
  if (lists.size() == 4) CHECK(lists[3].tasks.empty());

  // Prikaz: kazdy ma processId, na pozadi je len ten, ktory prezil tah.
  feed(R"({"method":"item/started","params":{"threadId":"main","item":{
          "type":"commandExecution","id":"exec-a","command":"ping -n 2",
          "processId":"1","source":"unifiedExecStartup",
          "status":"inProgress"}}})");
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
          "type":"commandExecution","id":"exec-a","command":"ping -n 2",
          "processId":"1","status":"completed","aggregatedOutput":"",
          "exitCode":0}}})");
  feed(R"({"method":"item/started","params":{"threadId":"main","item":{
          "type":"commandExecution","id":"exec-b","command":"ping -n 40",
          "processId":"2","source":"unifiedExecStartup",
          "status":"inProgress"}}})");
  CHECK_EQ(lists.size(), size_t{4});
  feed(R"({"method":"turn/completed","params":{"threadId":"main",
          "turn":{"id":"t1","status":"completed"}}})");
  CHECK_EQ(CountOf<agent::TurnEnded>(all), size_t{1});
  CHECK_EQ(lists.size(), size_t{5});
  if (lists.size() == 5 && lists[4].tasks.size() == 1) {
    CHECK_EQ(lists[4].tasks[0].id, std::string("exec-b"));
    CHECK(lists[4].tasks[0].kind == agent::TaskKind::Shell);
  } else {
    CHECK(false);
  }
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
          "type":"commandExecution","id":"exec-b","command":"ping -n 40",
          "processId":"2","status":"failed","aggregatedOutput":"",
          "exitCode":-1}}})");
  CHECK_EQ(lists.size(), size_t{6});
  if (lists.size() == 6) CHECK(lists[5].tasks.empty());
  CHECK(EventsOf<agent::Unrecognised>(all).empty());
}

void TestCodexSubagentSpeaker() {
  TEST("codex: polozky vlakna subagenta nesu jeho meno");
  proto::codex::Translator translator;
  translator.SetThread("main");
  std::vector<agent::Event> all;
  auto feed = [&](const char* line) {
    for (agent::Event& event : translator.Translate(proto::Json::parse(line))) {
      all.push_back(std::move(event));
    }
  };
  feed(R"({"method":"item/started","params":{"threadId":"main","item":{
      "type":"subAgentActivity","id":"call_1","kind":"started",
      "agentThreadId":"sub1","agentPath":"/root/agent_1"}}})");
  feed(R"({"method":"item/completed","params":{"threadId":"sub1","item":{
      "type":"agentMessage","id":"m1","text":"hotovo","phase":"final_answer"}}})");
  // Koniec subagenta ho vyradi zo zoznamu uloh, meno mu ostane.
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
      "type":"subAgentActivity","id":"subagent-completed-st1",
      "kind":"completed","agentThreadId":"sub1","agentPath":"/root/agent_1"}}})");
  feed(R"({"method":"item/completed","params":{"threadId":"sub1","item":{
      "type":"agentMessage","id":"m2","text":"este","phase":"final_answer"}}})");
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
      "type":"agentMessage","id":"m3","text":"moje","phase":"final_answer"}}})");
  const auto texts = EventsOf<agent::AssistantText>(all);
  CHECK_EQ(texts.size(), size_t{3});
  if (texts.size() == 3) {
    CHECK_EQ(texts[0].by, std::string("agent_1"));
    CHECK_EQ(texts[1].by, std::string("agent_1"));
    CHECK(texts[2].by.empty());
  }
  // Ziadost o povolenie ci otazka nesie threadId tiez (schema 0.160.0) a
  // dialog povie, kto sa pyta (claude-gui-b8n.10).
  CHECK_EQ(translator.Author(proto::Json::parse(R"({"threadId":"sub1"})")),
           std::string("agent_1"));
  CHECK(translator.Author(proto::Json::parse(R"({"threadId":"main"})")).empty());
  CHECK_EQ(translator.Author(proto::Json::parse(R"({"threadId":"x"})")),
           std::string("agent"));
  // Meno je agentPath, kym thread/read nepovie prezyvku (b8n.9).
  const auto unnamed = translator.TakeNewSubagents();
  CHECK_EQ(unnamed.size(), size_t{1});
  if (unnamed.size() == 1) CHECK_EQ(unnamed[0], std::string("sub1"));
  CHECK(translator.TakeNewSubagents().empty());
}

void TestCodexSubagentNickname() {
  TEST("codex: prezyvka z thread/read premenuje subagenta");
  proto::codex::Translator translator;
  translator.SetThread("main");
  std::vector<agent::Event> all;
  auto feed = [&](const char* line) {
    for (agent::Event& event : translator.Translate(proto::Json::parse(line))) {
      all.push_back(std::move(event));
    }
  };
  const char* spawn =
      R"({"method":"item/started","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"call_1","kind":"started",
          "agentThreadId":"sub1","agentPath":"/root/agent_1"}}})";
  feed(spawn);
  // Ta ista polozka v item/completed nepyta thread/read druhy raz.
  feed(R"({"method":"item/completed","params":{"threadId":"main","item":{
          "type":"subAgentActivity","id":"call_1","kind":"started",
          "agentThreadId":"sub1","agentPath":"/root/agent_1"}}})");
  CHECK_EQ(translator.TakeNewSubagents().size(), size_t{1});

  // Tvar odpovede z probe_codex_subagents.notes.md (spawn).
  const auto renamed = translator.Nickname(proto::Json::parse(R"({
      "id":"sub1","parentThreadId":"main","threadSource":"subagent",
      "agentNickname":"Peirce","agentRole":null})"));
  const auto lists = EventsOf<agent::BackgroundTasksChanged>(renamed);
  CHECK_EQ(lists.size(), size_t{1});
  if (lists.size() == 1 && lists[0].tasks.size() == 1) {
    CHECK_EQ(lists[0].tasks[0].description, std::string("Peirce"));
  } else {
    CHECK(false);
  }
  feed(R"({"method":"item/completed","params":{"threadId":"sub1","item":{
      "type":"agentMessage","id":"m1","text":"hotovo","phase":"final_answer"}}})");
  const auto texts = EventsOf<agent::AssistantText>(all);
  CHECK_EQ(texts.size(), size_t{1});
  if (texts.size() == 1) CHECK_EQ(texts[0].by, std::string("Peirce"));
  CHECK_EQ(translator.Author(proto::Json::parse(R"({"threadId":"sub1"})")),
           std::string("Peirce"));

  // Premyslanie subagenta nie je "premyslam" -- po "hotovo" by klamalo
  // (b8n.15).  Vlastne vlakno ano.
  const char* reasoning =
      R"({"method":"item/started","params":{"threadId":"%s","item":{
          "type":"reasoning","id":"r1","summary":[],"content":[]}}})";
  auto reasoningOf = [&](const std::string& thread) {
    std::string line = reasoning;
    line.replace(line.find("%s"), 2, thread);
    return translator.Translate(proto::Json::parse(line));
  };
  CHECK_EQ(CountOf<agent::ThinkingTick>(reasoningOf("sub1")), size_t{0});
  CHECK_EQ(CountOf<agent::ThinkingTick>(reasoningOf("main")), size_t{1});

  // Bez prezyvky, alebo cudzie vlakno: nic sa nemeni.
  CHECK(translator
            .Nickname(proto::Json::parse(
                R"({"id":"sub1","agentNickname":null})"))
            .empty());
  CHECK(translator
            .Nickname(proto::Json::parse(
                R"({"id":"other","agentNickname":"Mill"})"))
            .empty());
  CHECK_EQ(translator.Author(proto::Json::parse(R"({"threadId":"sub1"})")),
           std::string("Peirce"));
}

void TestBackgroundText() {
  TEST("stavovy riadok: pocet uloh na pozadi");
  i18n::SetLanguage(i18n::Lang::kSlovak);
  using agent::TaskKind;
  std::vector<agent::BackgroundTask> tasks;
  CHECK(model::BackgroundText(tasks).empty());
  CHECK(model::TurnStatus(L"pracujem", tasks) == L"pracujem");
  tasks = {{"1", TaskKind::Agent, ""}, {"2", TaskKind::Agent, ""},
           {"3", TaskKind::Shell, ""}};
  CHECK(model::BackgroundText(tasks) == L"na pozadí: 2 agenti, 1 príkaz");
  CHECK(model::TurnStatus(L"pracujem", tasks) ==
        L"pracujem; na pozadí: 2 agenti, 1 príkaz");
  CHECK(model::TurnStatus(L"", {{"3", TaskKind::Shell, ""}}) ==
        L"na pozadí: 1 príkaz");
}

void TestCodexReviewerDenial() {
  TEST("codex auto: zamietnutie recenzentom povie kto a preco");
  proto::codex::Translator translator;
  std::vector<agent::Event> events;
  for (const char* line : {
           R"({"method":"item/started","params":{"item":{
               "type":"commandExecution","id":"exec-cb02",
               "command":"pwsh -Command 'curl.exe https://example.com'",
               "source":"agent","status":"inProgress",
               "aggregatedOutput":null,"exitCode":null}}})",
           R"({"method":"item/autoApprovalReview/started","params":{
               "targetItemId":"exec-cb02","review":{"status":"inProgress",
               "riskLevel":null,"userAuthorization":null,"rationale":null},
               "action":{"type":"command","source":"unifiedExec"}}})",
           R"({"method":"guardianWarning","params":{"threadId":"t",
               "message":"Automatic approval review denied (risk: critical, authorization: high): Policy says no."}})",
           R"({"method":"item/autoApprovalReview/completed","params":{
               "targetItemId":"exec-cb02","decisionSource":"agent",
               "review":{"status":"denied","riskLevel":"critical",
                         "userAuthorization":"high",
                         "rationale":"Policy says no."},
               "action":{"type":"command","source":"unifiedExec"}}})",
           R"({"method":"item/completed","params":{"item":{
               "type":"commandExecution","id":"exec-cb02",
               "command":"pwsh -Command 'curl.exe https://example.com'",
               "source":"agent","status":"declined",
               "aggregatedOutput":null,"exitCode":null}}})",
       }) {
    for (agent::Event& event : translator.Translate(proto::Json::parse(line))) {
      events.push_back(std::move(event));
    }
  }
  // Recenzent nie je neznama sprava: started a warning su zamerne ticho.
  CHECK(EventsOf<agent::Unrecognised>(events).empty());
  const auto results = EventsOf<agent::ToolCallFinished>(events);
  CHECK_EQ(results.size(), size_t{1});
  if (!results.empty()) {
    const agent::ToolResult& result = results[0].result;
    CHECK(result.isError);
    CHECK_EQ(result.text, i18n::Utf8(i18n::Str::kAutoReviewDenied) +
                              ": Policy says no.");
  }

  // Schvalenie nic neprida: vysledok je vystup prikazu, ako po ano citatela.
  proto::codex::Translator approving;
  approving.Translate(proto::Json::parse(
      R"({"method":"item/autoApprovalReview/completed","params":{
          "targetItemId":"exec-ok","review":{"status":"approved",
          "rationale":"Fine."}}})"));
  const auto approved = approving.Translate(proto::Json::parse(
      R"({"method":"item/completed","params":{"item":{
          "type":"commandExecution","id":"exec-ok","status":"completed",
          "aggregatedOutput":"200","exitCode":0}}})"));
  const auto approvedResults = EventsOf<agent::ToolCallFinished>(approved);
  CHECK_EQ(approvedResults.size(), size_t{1});
  if (!approvedResults.empty()) {
    CHECK_EQ(approvedResults[0].result.text, std::string("200"));
    CHECK(!approvedResults[0].result.isError);
  }
}

void TestCodexFixtureAsk(const std::string& dir) {
  TEST("codex fixtura ask: otazka je klucovana id, odpoved je pole");
  CodexReplay replay;
  std::vector<agent::Question> asked;
  agent::ToolCall call;
  if (!ReplayCodex(dir + "/codex-ask.jsonl", &replay,
                   [&](const proto::Json& message,
                       const proto::codex::Translator&) {
                     if (message.value("method", std::string()) ==
                         "item/tool/requestUserInput") {
                       asked = proto::codex::ReadQuestions(message["params"]);
                       call = proto::codex::QuestionCall(message["params"]);
                     }
                   })) {
    return;
  }
  CHECK_EQ(asked.size(), size_t{1});
  if (asked.empty()) return;
  CHECK_EQ(asked[0].id, std::string("drink_preference"));
  CHECK_EQ(asked[0].text, std::string("Pijem radšej čaj alebo kávu?"));
  CHECK_EQ(asked[0].header, std::string("Nápoj"));
  CHECK(asked[0].allowsOther);
  CHECK_EQ(asked[0].options.size(), size_t{2});
  CHECK(call.kind == agent::ToolKind::Question);
  CHECK(!call.id.empty());

  // Presne odpoved, s ktorou model pri sonde pokracoval.
  agent::QuestionAnswer answer;
  answer.chosen = {{"Čaj"}};
  CHECK_EQ(proto::codex::MakeQuestionAnswer(asked, answer),
           proto::Json::parse(
               R"({"answers":{"drink_preference":{"answers":["Čaj"]}}})"));
  const agent::ToolResult result =
      proto::codex::QuestionResult(call.id, asked, answer);
  CHECK(!result.isError);
  CHECK(result.text.find("Čaj") != std::string::npos);
  answer.declined = true;
  CHECK_EQ(proto::codex::MakeQuestionAnswer(asked, answer),
           proto::Json::parse(R"({"answers":{}})"));
  CHECK(proto::codex::QuestionResult(call.id, asked, answer).isError);

  // request_user_input_async: model si ho pri overeni naostro (4. 10. 2026)
  // vybral namiesto blokujuceho.  Stream z toho nie je zachyteny, takze toto
  // NIE JE fixtura: tvar polozky je zo schemy (ThreadItem agentMessage,
  // AsyncUserInputQuestion) a text a otazka doslovne z rolloutu tej session.
  proto::Json async = proto::Json::parse(R"({
    "method": "item/completed",
    "params": {"item": {"type": "agentMessage", "id": "call_e6Z",
      "text": "Čaj alebo káva?\n- Čaj\n- Káva", "phase": "final_answer",
      "memoryCitation": null, "delivery": "async",
      "questions": [{"title": "Čaj alebo káva?", "options": ["Čaj", "Káva"]}]},
      "threadId": "t", "turnId": "u"}})");
  proto::codex::Translator translator;
  const std::vector<agent::Event> events = translator.Translate(async);
  // Blok otazky, nie text s odrazkami -- ten by ju zopakoval.
  CHECK(EventsOf<agent::AssistantText>(events).empty());
  const auto posed = EventsOf<agent::ToolCallStarted>(events);
  CHECK_EQ(posed.size(), size_t{1});
  if (!posed.empty()) {
    CHECK(posed[0].call.kind == agent::ToolKind::Question);
    CHECK_EQ(posed[0].call.questions.size(), size_t{1});
  }
  const auto byPrompt = EventsOf<agent::QuestionByPrompt>(events);
  CHECK_EQ(byPrompt.size(), size_t{1});
  // Nesie id volania, aby panel vedel vysledok (odpoved alebo "bez
  // odpovede") zaradit za neho -- claude-gui-lkk.44.11.
  if (!byPrompt.empty() && !posed.empty()) {
    CHECK_EQ(byPrompt[0].callId, std::string("call_e6Z"));
    CHECK_EQ(byPrompt[0].callId, posed[0].call.id);
    model::Transcript transcript;
    transcript.Append(events);
    agent::ToolResult dismissed;
    dismissed.callId = byPrompt[0].callId;
    dismissed.text = "bez odpovede";
    dismissed.isError = true;
    transcript.Append({agent::ToolCallFinished{dismissed}});
    std::string problem;
    CHECK(transcript.CheckInvariants(&problem));
    CHECK_EQ(transcript.blocks().size(), size_t{2});
    CHECK(transcript.blocks()[1].kind == model::BlockKind::ToolResult);
    CHECK_EQ(transcript.blocks()[1].summary, std::wstring(L"chyba: bez odpovede"));
  }
  if (!byPrompt.empty() && !byPrompt[0].questions.empty()) {
    const agent::Question& question = byPrompt[0].questions[0];
    CHECK_EQ(question.text, std::string("Čaj alebo káva?"));
    CHECK_EQ(question.options.size(), size_t{2});
    CHECK(question.allowsOther);
  }
  // V historii sa otazka uz neponuka znova, len sa ukaze.
  proto::Json resumed = {
      {"thread", {{"turns", proto::Json::array({{{"status", "completed"},
                    {"items", proto::Json::array({async["params"]["item"]})}}})}}}};
  const std::vector<agent::Event> history =
      proto::codex::TranslateHistory(resumed);
  CHECK_EQ(EventsOf<agent::ToolCallStarted>(history).size(), size_t{1});
  CHECK(EventsOf<agent::QuestionByPrompt>(history).empty());
}

void TestCodexFixtureInterrupt(const std::string& dir) {
  TEST("codex fixtura interrupt: tah konci svojim turn/completed");
  CodexReplay replay;
  if (!ReplayCodex(dir + "/codex-interrupt.jsonl", &replay)) return;
  const auto ends = EventsOf<agent::TurnEnded>(replay.events);
  CHECK_EQ(ends.size(), size_t{1});
  if (!ends.empty()) {
    CHECK(ends[0].outcome == agent::TurnOutcome::Interrupted);
  }
  // Zaciatok tahu hovori turn/started, nie nas prompt (claude-gui-lkk.5.23).
  CHECK_EQ(EventsOf<agent::TurnStarted>(replay.events).size(), size_t{1});
  // Za koncom tahu este chodi vystup prikazu, ktory nikdy neskoncil.  Do
  // prepisu z neho nesmie nic pribudnut.
  CHECK(std::holds_alternative<agent::TurnEnded>(replay.events.back()));
  // Prikaz bezal, ked prisiel koniec -- vo fixture vysledok nema.
  CheckCallsHaveResults(replay.transcript, 1);

  // Naozivo (4. 10. 2026) vsak prerusenie prikaz nezabilo, dobehol a jeho
  // item/completed prislo po konci tahu.  Polozka je skopirovana z fixtury,
  // len s dokoncenym stavom.  Volanie sa nesmie objavit druhykrat -- vysledok
  // patri za to povodne.
  proto::Json running;
  for (const proto::Json& message : replay.messages) {
    if (message.value("method", std::string()) == "item/started" &&
        message["params"]["item"].value("type", std::string()) ==
            "commandExecution") {
      running = message;
    }
  }
  CHECK(!running.is_null());
  if (running.is_null()) return;
  proto::Json late = running;
  late["method"] = "item/completed";
  late["params"]["item"]["status"] = "completed";
  late["params"]["item"]["aggregatedOutput"] = "koniec\r\n";
  late["params"]["item"]["exitCode"] = 0;
  const std::vector<agent::Event> after = replay.translator.Translate(late);
  CHECK_EQ(after.size(), size_t{1});
  CHECK(EventsOf<agent::ToolCallStarted>(after).empty());
  replay.transcript.Append(after);
  CheckCallsHaveResults(replay.transcript);
  // Koncovy zlom riadku, ktory Codex nechava, z vystupu zmizne.
  const auto finished = EventsOf<agent::ToolCallFinished>(after);
  if (!finished.empty()) {
    CHECK_EQ(finished[0].result.text, std::string("koniec"));
  }
}

void TestCodexFixtureReasoning(const std::string& dir) {
  TEST("codex fixtura reasoning: suhrn premyslania je blok");
  CodexReplay replay;
  if (!ReplayCodex(dir + "/codex-reasoning.jsonl", &replay)) return;
  CHECK_EQ(EventsOf<agent::ThinkingTick>(replay.events).size(), size_t{1});
  const auto thinking = EventsOf<agent::Thinking>(replay.events);
  CHECK_EQ(thinking.size(), size_t{1});
  if (!thinking.empty()) {
    CHECK(thinking[0].text.find("Vypočítavam") != std::string::npos);
  }
  CHECK(CountKinds(replay.transcript).count(model::BlockKind::Thinking) > 0);
}

void TestCodexFailedTurnError() {
  TEST("codex: zlyhany tah povie svoju chybu");
  proto::codex::Translator translator;
  translator.SetThread("main");
  // Tvar naostro odmietnuteho modelu: message je cele telo odpovede servera
  // ako JSON retazec, citatel ma pocut len vetu z neho.
  const auto events = translator.Translate(proto::Json::parse(
      R"({"method":"turn/completed","params":{"threadId":"main","turn":{
          "id":"t1","status":"failed","error":{"additionalDetails":null,
          "codexErrorInfo":"other","message":"{\"type\":\"error\",\"status\":400,\"error\":{\"type\":\"invalid_request_error\",\"message\":\"The 'gpt-6.1-sol' model is not supported when using Codex with a ChatGPT account.\"}}"}}}})"));
  const auto texts = EventsOf<agent::AssistantText>(events);
  CHECK_EQ(texts.size(), size_t{1});
  if (!texts.empty()) {
    CHECK_EQ(texts[0].text, std::string("The 'gpt-6.1-sol' model is not "
                                        "supported when using Codex with a "
                                        "ChatGPT account."));
    CHECK(texts[0].by.empty());
  }
  CHECK(EventsOf<agent::SignInRequired>(events).empty());
  // Text pred koncom tahu, aby ho ohlasenie povedalo skor nez "hotovo".
  CHECK(!events.empty() && std::holds_alternative<agent::TurnEnded>(events.back()));

  // Obycajna veta, aj zatvorka, ktora nie je JSON, ide nezmenena.
  for (const std::string message : {"Something broke.", "{not json"}) {
    proto::Json turn = proto::Json::parse(
        R"({"method":"turn/completed","params":{"threadId":"main",
            "turn":{"id":"t3","status":"failed","error":{}}}})");
    turn["params"]["turn"]["error"]["message"] = message;
    const auto plain = EventsOf<agent::AssistantText>(translator.Translate(turn));
    CHECK_EQ(plain.size(), size_t{1});
    if (!plain.empty()) CHECK_EQ(plain[0].text, message);
  }

  // Uspesny tah chybu nema.
  const auto ok = translator.Translate(proto::Json::parse(
      R"({"method":"turn/completed","params":{"threadId":"main",
          "turn":{"id":"t2","status":"completed"}}})"));
  CHECK(EventsOf<agent::AssistantText>(ok).empty());
}

void TestCodexFixtureNoAuth(const std::string& dir) {
  TEST("codex fixtura noauth: neprihlasenie pred tahom aj na jeho konci");
  CodexReplay replay;
  if (!ReplayCodex(dir + "/codex-noauth.jsonl", &replay)) return;
  // Tah: desat chyb s 401 a willRetry, potom turn/completed failed.  Hlasi sa
  // len to posledne.
  CHECK_EQ(EventsOf<agent::SignInRequired>(replay.events).size(), size_t{1});
  CHECK_EQ(CountKinds(replay.transcript)[model::BlockKind::SignInRequired],
           size_t{1});
  // Text 401 nie je pre citatela, neprihlasenie povie panel svojimi slovami.
  CHECK(EventsOf<agent::AssistantText>(replay.events).empty());
  const auto ended = EventsOf<agent::TurnEnded>(replay.events);
  CHECK_EQ(ended.size(), size_t{1});
  if (!ended.empty()) {
    CHECK(ended[0].outcome == agent::TurnOutcome::Failed);
  }
  CHECK(EventsOf<agent::SessionEnded>(replay.events).empty());

  // account/read: odpoved je vo fixture, preklada ju backend, nie Translator.
  size_t accounts = 0;
  for (const proto::Json& message : replay.messages) {
    const proto::Json* result = nullptr;
    if (auto found = message.find("result");
        found != message.end() && found->contains("requiresOpenaiAuth")) {
      result = &*found;
    }
    if (result == nullptr) continue;
    ++accounts;
    CHECK(proto::codex::NeedsSignIn(*result));
  }
  CHECK_EQ(accounts, size_t{1});

  // Sonda zacala a zrusila dve prihlasenia, chatgpt a chatgptDeviceCode.
  // Kazde konci account/login/completed so success false a dovodom.
  const auto finished = EventsOf<agent::SignInFinished>(replay.events);
  CHECK_EQ(finished.size(), size_t{2});
  for (const agent::SignInFinished& one : finished) {
    CHECK(!one.signedIn);
    CHECK(!one.error.empty());
  }
  // Odpoved na account/login/start preklada backend.  Typ chatgpt da len
  // authUrl s navratom na 127.0.0.1:1455, chatgptDeviceCode adresu a kod.
  size_t starts = 0, withCode = 0;
  for (const proto::Json& message : replay.messages) {
    auto found = message.find("result");
    if (found == message.end() || !found->contains("loginId")) continue;
    ++starts;
    agent::SignInPrompt prompt;
    std::string loginId;
    CHECK(proto::codex::ParseSignInStart(*found, &prompt, &loginId));
    CHECK(!prompt.wantsCode);
    CHECK(!loginId.empty());
    if (prompt.userCode.empty()) {
      CHECK(prompt.url.rfind("https://auth.openai.com/oauth/authorize?", 0) ==
            0);
      continue;
    }
    ++withCode;
    CHECK_EQ(prompt.url, std::string("https://auth.openai.com/codex/device"));
    CHECK_EQ(prompt.userCode, std::string("UB40-DMHQD"));
  }
  CHECK_EQ(starts, size_t{2});
  CHECK_EQ(withCode, size_t{1});

  // Vlakno spred prihlasenia ma model pre API kluc; konto ChatGPT ho
  // v model/list nema a dostane predvoleny.  Ponukany model zostava.
  const proto::Json models = proto::Json::parse(
      R"({"data": [{"id": "gpt-6-luna", "model": "gpt-6-luna",
                    "isDefault": true},
                   {"id": "gpt-5.5", "model": "gpt-5.5", "isDefault": false}],
          "nextCursor": null})");
  CHECK_EQ(proto::codex::ReplacementModel(models, "gpt-6.1-sol"),
           std::string("gpt-6-luna"));
  CHECK_EQ(proto::codex::ReplacementModel(models, "gpt-5.5"), std::string());
  CHECK_EQ(proto::codex::ReplacementModel(models, "gpt-6-luna"),
           std::string());
  CHECK_EQ(proto::codex::ReplacementModel(proto::Json::object(), "x"),
           std::string());

  // Katalog pre F5: poradie Codexu, bez skrytych, meno z displayName.
  // SetModel berie pole model, nie id.
  const auto catalog = proto::codex::ModelCatalog(proto::Json::parse(
      R"({"data": [{"id": "a", "model": "gpt-6-luna",
                    "displayName": "GPT-6-Luna",
                    "description": "Fast and affordable model.",
                    "hidden": false, "isDefault": true,
                    "supportedReasoningEfforts": [
                      {"reasoningEffort": "low", "description": "Fast"},
                      {"reasoningEffort": "max", "description": "Hard"}],
                    "defaultReasoningEffort": "low"},
                   {"id": "x", "model": "gpt-old", "displayName": "Old",
                    "hidden": true},
                   {"id": "b", "model": "gpt-5.6-terra"},
                   {"id": "c"}],
          "nextCursor": null})"));
  CHECK_EQ(catalog.size(), size_t{2});
  if (catalog.size() == 2) {
    CHECK_EQ(catalog[0].id, std::string("gpt-6-luna"));
    CHECK_EQ(catalog[0].name, std::string("GPT-6-Luna"));
    CHECK_EQ(catalog[0].description,
             std::string("Fast and affordable model."));
    CHECK_EQ(catalog[1].id, std::string("gpt-5.6-terra"));
    CHECK_EQ(catalog[1].name, std::string("gpt-5.6-terra"));
    CHECK(catalog[1].description.empty());
    // Stupne effortu v poradi Codexu; model bez nich ich nema.
    CHECK_EQ(catalog[0].efforts.size(), size_t{2});
    if (catalog[0].efforts.size() == 2) {
      CHECK_EQ(catalog[0].efforts[0], std::string("low"));
      CHECK_EQ(catalog[0].efforts[1], std::string("max"));
    }
    CHECK(catalog[1].efforts.empty());
  }
  CHECK(proto::codex::ModelCatalog(proto::Json::object()).empty());
  const agent::Capabilities codex = proto::codex::CodexCapabilities();
  CHECK(codex.switchModel);
  CHECK(!codex.switchModelInTurn);
  CHECK(codex.switchEffort);
  CHECK(!codex.switchEffortInTurn);

  // Rezim nesie aj effort: kazda zmena ho musi pomenovat, prazdny je null
  // a jedina cesta spat k predvolenemu (probe_codex_model, effortreset).
  const proto::Json collaboration =
      proto::codex::CollaborationMode("plan", "gpt-6-luna", "high");
  CHECK_EQ(collaboration.value("mode", std::string()), std::string("plan"));
  CHECK_EQ(collaboration["settings"].value("model", std::string()),
           std::string("gpt-6-luna"));
  CHECK_EQ(collaboration["settings"].value("reasoning_effort", std::string()),
           std::string("high"));
  const proto::Json noEffort =
      proto::codex::CollaborationMode("default", "gpt-6-luna", "");
  CHECK(noEffort["settings"].contains("reasoning_effort"));
  CHECK(noEffort["settings"]["reasoning_effort"].is_null());

  // Prihlaseny ucet ma requiresOpenaiAuth tiez true; rozhoduje account.
  CHECK(!proto::codex::NeedsSignIn(proto::Json::parse(
      R"({"account": {"type": "chatgpt", "email": "x@example.invalid"},
          "requiresOpenaiAuth": true})")));
  CHECK(!proto::codex::NeedsSignIn(proto::Json::parse(
      R"({"account": null, "requiresOpenaiAuth": false})")));
  // Druhy tvar zo schemy, ktory sonda nevidela.
  CHECK(proto::codex::FailedOnSignIn(
      proto::Json::parse(R"({"codexErrorInfo": "unauthorized"})")));
  CHECK(!proto::codex::FailedOnSignIn(
      proto::Json::parse(R"({"codexErrorInfo": "usageLimitExceeded"})")));
  CHECK(!proto::codex::FailedOnSignIn(proto::Json::parse(
      R"({"codexErrorInfo": {"httpConnectionFailed":
          {"httpStatusCode": 500}}})")));

  // account/rateLimits/read hned po starte, tvar zo sondy
  // probe_codex_ratelimits: ten isty RateLimitSnapshot ako v notifikacii.
  const proto::Json read = proto::Json::parse(
      R"({"ordinaryUsageAllowed": true,
          "rateLimits": {"limitId": "codex", "primary": {"usedPercent": 5,
            "windowDurationMins": 43200, "resetsAt": 1795081787},
            "secondary": null, "planType": "free",
            "rateLimitReachedType": null}})");
  const agent::RateLimitChanged limit =
      proto::codex::RateLimits(read["rateLimits"]);
  CHECK_EQ(limit.windows.size(), size_t{1});
  if (!limit.windows.empty()) {
    CHECK_EQ(limit.windows[0].minutes, 43200);
    CHECK(limit.windows[0].used > 0.049 && limit.windows[0].used < 0.051);
    CHECK_EQ(limit.windows[0].resetsAt, 1795081787LL);
  }
  CHECK(limit.state != agent::LimitState::Exhausted);
  CHECK(proto::codex::RateLimits(proto::Json::parse(
            R"({"primary": null, "rateLimitReachedType": "rate_limit_reached"})"))
            .state == agent::LimitState::Exhausted);
}

void TestPromptAnchor(const std::string& dir) {
  TEST("kotva promptu: ziva prichadza az po odoslani a patri spravnemu bloku");
  // Model: slash prikaz, ktory CLI vykona samo, sa neozve -- kotva preto
  // nejde najstarsiemu promptu bez nej, ale tomu s rovnakym textom.
  {
    model::Transcript transcript;
    transcript.AppendUserPrompt(L"/clear");
    transcript.AppendUserPrompt(L"prvy\r\nriadok");
    transcript.Append({agent::PromptAnchored{"prvy\nriadok", "u1"}});
    CHECK(transcript.blocks()[0].sourceId.empty());
    CHECK_EQ(transcript.blocks()[1].sourceId, std::string("u1"));
    // Prompt, ktory sa neozval nikdy (proces skoncil), nesmie dostat kotvu
    // neskorsieho s tym istym textom: ten by po obnoveni ukazal inam.
    transcript.AppendUserPrompt(L"znova");
    transcript.AppendUserPrompt(L"iny");
    transcript.Append({agent::PromptAnchored{"iny", "u2"}});
    transcript.AppendUserPrompt(L"znova");
    transcript.Append({agent::PromptAnchored{"znova", "u3"}});
    CHECK(transcript.blocks()[2].sourceId.empty());
    CHECK_EQ(transcript.blocks()[3].sourceId, std::string("u2"));
    CHECK_EQ(transcript.blocks()[4].sourceId, std::string("u3"));
    // Kotva bez promptu nespravi nic a nic nepokazi.
    CHECK(transcript.Append({agent::PromptAnchored{"nikde", "u4"}}).empty());
    std::string problem;
    CHECK(transcript.CheckInvariants(&problem));
  }

  // Prompt, ktory adapter vykonal sam (/clear Codexu), kotvu nedostane nikdy.
  // Taky prompt je vybaveny ako prompt s kotvou: neskorsia kotva toho isteho
  // textu patri neskorsiemu promptu, nie jemu.
  {
    model::Transcript transcript;
    transcript.AppendUserPrompt(L"/clear");
    CHECK(transcript.Append({agent::PromptUnanchored{"/clear"}}).empty());
    CHECK(transcript.blocks()[0].neverAnchored);
    transcript.AppendUserPrompt(L"/clear");
    transcript.Append({agent::PromptAnchored{"/clear", "u1"}});
    CHECK(transcript.blocks()[0].sourceId.empty());
    CHECK(!transcript.blocks()[1].neverAnchored);
    CHECK_EQ(transcript.blocks()[1].sourceId, std::string("u1"));
    // Bez promptu nespravi nic.
    transcript.Append({agent::PromptUnanchored{"nikde"}});
    std::string problem;
    CHECK(transcript.CheckInvariants(&problem));
  }

  // Claude: kotvu nesie ozvena (--replay-user-messages), nie iny user
  // zaznam; ozvena set_model nie je prompt.  Tvary z
  // tools/probe_midturn.notes.md a tools/probe_set_model.notes.md.
  {
    auto anchors = [](const char* json) {
      return EventsOf<agent::PromptAnchored>(
          proto::TranslateRecord(proto::Json::parse(json)));
    };
    const auto echoed = anchors(
        R"({"type": "user", "isReplay": true, "uuid": "u1",
            "message": {"role": "user",
                        "content": [{"type": "text", "text": "dva"}]}})");
    CHECK_EQ(echoed.size(), size_t{1});
    if (echoed.size() == 1) {
      CHECK_EQ(echoed[0].text, std::string("dva"));
      CHECK_EQ(echoed[0].sourceId, std::string("u1"));
    }
    CHECK(anchors(R"({"type": "user", "uuid": "u2", "message": {"role":
                      "user", "content": "bez ozveny"}})")
              .empty());
    CHECK(anchors(R"({"type": "user", "isReplay": true, "uuid": "u3",
                      "message": {"role": "user", "content":
                      "<local-command-stdout>Set model to `haiku`</local-command-stdout>"}})")
              .empty());

    // Skill sa ozve ako zaznam slash prikazu; kotva nesie to, co citatel
    // napisal (tools/probe_local_echo.notes.md).
    const auto skill = anchors(
        R"({"type": "user", "isReplay": true, "uuid": "u5",
            "message": {"role": "user", "content":
            "<command-message>probe-gamma</command-message>\n<command-name>/probe-gamma</command-name>\n<command-args>raz  dva</command-args>"}})");
    CHECK_EQ(skill.size(), size_t{1});
    if (skill.size() == 1) {
      CHECK_EQ(skill[0].text, std::string("/probe-gamma raz  dva"));
      CHECK_EQ(skill[0].sourceId, std::string("u5"));
    }
    // /clear sa neozve, ale reset nesie uuid jeho zaznamu na zaciatku
    // noveho rozhovoru.
    const auto cleared = anchors(
        R"({"type": "conversation_reset", "trigger": "clear",
            "new_conversation_id": "x", "user_message_uuid": "u6",
            "session_id": "s1"})");
    CHECK_EQ(cleared.size(), size_t{1});
    if (cleared.size() == 1) {
      CHECK_EQ(cleared[0].text, std::string("/clear"));
      CHECK_EQ(cleared[0].sourceId, std::string("u6"));
    }
    CHECK(anchors(R"({"type": "conversation_reset", "trigger": "clear"})")
              .empty());
  }

  // Tvar slash prikazu na disku: oba poradia tagov, argumenty len ked su,
  // isMeta a prompt, ktory o tagu len hovori, nie su prikaz.
  {
    auto slash = [](const char* content, bool meta = false) {
      proto::Json record = {{"type", "user"},
                            {"message", {{"role", "user"},
                                         {"content", content}}}};
      if (meta) record["isMeta"] = true;
      return proto::SlashCommandText(record);
    };
    CHECK_EQ(slash("<command-name>/clear</command-name>\n            "
                   "<command-message>clear</command-message>\n            "
                   "<command-args></command-args>"),
             std::string("/clear"));
    CHECK_EQ(slash("<command-name>/model</command-name>\n            "
                   "<command-message>model</command-message>\n            "
                   "<command-args> opus </command-args>"),
             std::string("/model opus"));
    CHECK_EQ(slash("<command-message>init</command-message>\n"
                   "<command-name>/init</command-name>"),
             std::string("/init"));
    CHECK(slash("<command-name>/clear</command-name>", true).empty());
    CHECK(slash("co robi <command-name>/clear</command-name>?").empty());
    CHECK(slash("<local-command-caveat>x</local-command-caveat>").empty());
    CHECK(proto::SlashCommandText(proto::Json::parse(
              R"({"type": "assistant", "message": {"content":
                  "<command-name>/clear</command-name>"}})"))
              .empty());

    // Obnovena historia ukaze slash prikaz ako prompt s uuid zaznamu, aby
    // sa k nemu vratila zalozka.  Zoznam rozhovorov ho dalej nevidi.
    std::vector<proto::Json> records = {
        proto::Json::parse(
            R"({"type": "user", "isMeta": true, "uuid": "m1", "message":
                {"role": "user", "content":
                "<local-command-caveat>Caveat</local-command-caveat>"}})"),
        proto::Json::parse(
            R"({"type": "user", "uuid": "c1", "message": {"role": "user",
                "content": "<command-name>/clear</command-name>\n<command-message>clear</command-message>\n<command-args></command-args>"}})"),
        proto::Json::parse(
            R"({"type": "user", "uuid": "p1", "message": {"role": "user",
                "content": "ahoj"}})")};
    const auto prompts =
        EventsOf<agent::UserPrompt>(proto::TranslateHistory(records, nullptr));
    CHECK_EQ(prompts.size(), size_t{2});
    if (prompts.size() == 2) {
      CHECK_EQ(prompts[0].text, std::string("/clear"));
      CHECK_EQ(prompts[0].sourceId, std::string("c1"));
      CHECK_EQ(prompts[1].text, std::string("ahoj"));
    }
    CHECK(proto::HumanPromptText(records[1]).empty());
  }

  // Lokalny prikaz okrem /clear sa neozve; kotvu najde adapter v subore
  // session pri result (tools/probe_local_echo.notes.md).  Zaznam, ktoreho
  // uuid uz blok ma, sa nevezme -- starsi /context s tym istym textom.
  {
    auto command = [](const char* uuid, const char* name) {
      return proto::Json{
          {"type", "user"},
          {"uuid", uuid},
          {"message",
           {{"role", "user"},
            {"content", std::string("<command-name>") + name +
                            "</command-name>\n<command-message>x"
                            "</command-message>\n<command-args>"
                            "</command-args>"}}}};
    };
    proto::SlashAnchors slash;
    slash.Anchored({}, "old");  // z historie
    slash.Sent("ahoj");         // nie slash, kotvi ozvena
    slash.Sent("  /context ");
    slash.Sent("/clear");
    slash.Sent("/context");
    CHECK(slash.waiting());
    slash.Anchored("/clear", "c1");  // conversation_reset
    // Druhy /context este nie je zapisany: dostane kotvu az neskor, a nie
    // tu staru.
    std::vector<proto::Json> records = {command("old", "/context"),
                                        command("c1", "/clear"),
                                        command("n1", "/context")};
    auto found = slash.Find(records);
    CHECK_EQ(found.size(), size_t{1});
    if (found.size() == 1) {
      CHECK_EQ(found[0].text, std::string("/context"));
      CHECK_EQ(found[0].sourceId, std::string("n1"));
    }
    CHECK(slash.waiting());
    records.push_back(command("n2", "/context"));
    found = slash.Find(records);
    CHECK_EQ(found.size(), size_t{1});
    if (found.size() == 1) CHECK_EQ(found[0].sourceId, std::string("n2"));
    CHECK(!slash.waiting());
    CHECK(slash.Find(records).empty());

    // Dva rovnake naraz: v poradi, v akom su v subore.
    slash.Sent("/usage");
    slash.Sent("/usage");
    records.push_back(command("s1", "/usage"));
    records.push_back(command("s2", "/usage"));
    found = slash.Find(records);
    CHECK_EQ(found.size(), size_t{2});
    if (found.size() == 2) {
      CHECK_EQ(found[0].sourceId, std::string("s1"));
      CHECK_EQ(found[1].sourceId, std::string("s2"));
    }
    // Koniec procesu: co caka, uz nepride.
    slash.Sent("/cost");
    slash.Clear();
    CHECK(!slash.waiting());
  }

  // Codex: kotvou je id itemu userMessage, ten isty v historii (overene,
  // tools/probe_anchor_codex.notes.md).  Prompt sa najprv napise, ako to
  // robi panel, a az potom prehra stream.
  bool ok = false;
  const auto messages = ReadJsonl(dir + "/codex-multi.jsonl", &ok);
  std::string text;
  std::string id;
  for (const proto::Json& message : messages) {
    if (message.value("method", std::string()) != "item/completed") continue;
    const proto::Json& item = message["params"]["item"];
    if (item.value("type", std::string()) != "userMessage") continue;
    text = item["content"][0].value("text", std::string());
    id = item.value("id", std::string());
    break;
  }
  CHECK(!text.empty() && !id.empty());
  CodexReplay replay;
  replay.transcript.AppendUserPrompt(model::Utf16FromUtf8(text));
  if (!ReplayCodex(dir + "/codex-multi.jsonl", &replay)) return;
  CHECK(replay.transcript.blocks().front().kind ==
        model::BlockKind::UserPrompt);
  CHECK_EQ(replay.transcript.blocks().front().sourceId, id);
  CHECK(CheckAnchors(replay.transcript, __FILE__, __LINE__) > 1);
}

void TestCodexFixtureResume(const std::string& dir) {
  TEST("codex fixtura resume: historia prichadza v tvare streamu");
  bool ok = false;
  const auto messages = ReadJsonl(dir + "/codex-resume.jsonl", &ok);
  if (!ok) {
    Fail(__FILE__, __LINE__, "chyba codex-resume.jsonl");
    return;
  }
  const proto::Json* resumed = nullptr;
  for (const proto::Json& message : messages) {
    if (proto::codex::KindOf(message) == proto::codex::MessageKind::Response &&
        message.contains("result") && message["result"].contains("thread")) {
      resumed = &message;
    }
  }
  CHECK(resumed != nullptr);
  if (resumed == nullptr) return;

  const std::vector<agent::Event> history =
      proto::codex::TranslateHistory((*resumed)["result"]);
  model::Transcript transcript;
  const model::HistoryCounts counts =
      model::RestoreHistory(history, &transcript);
  std::string problem;
  CHECK(transcript.CheckInvariants(&problem));
  CHECK_EQ(transcript.unknownCount(), size_t{0});
  CHECK_EQ(counts.prompts, size_t{1});
  const auto kinds = CountKinds(transcript);
  // Zamietnuty prikaz sa do historie neuklada (odmerane), takze z troch
  // zostali dva -- jeden uspesny, jeden zlyhany.
  CHECK_EQ(kinds.at(model::BlockKind::ToolUse), size_t{2});
  CHECK_EQ(kinds.at(model::BlockKind::ToolResult), size_t{2});
  CHECK_EQ(kinds.at(model::BlockKind::AssistantText), size_t{2});
  CheckCallsHaveResults(transcript);
  // Kotvou je id itemu, prompt nevynimajuc.
  CHECK(CheckAnchors(transcript, __FILE__, __LINE__) > 0);
  // Prompt je prvy blok, ako po obnoveni Claude.
  CHECK(transcript.blocks().front().kind == model::BlockKind::UserPrompt);
  // Cesty sa skracuju voci projektu, a ten sa vie z odpovede.
  CHECK(!EventsOf<agent::WorkingDirectory>(history).empty());
  const auto models = EventsOf<agent::ModelChanged>(history);
  CHECK(!models.empty());
  // Rezim obnoveneho threadu: untrusted + workspaceWrite nie je predvolba.
  const proto::Json& result = (*resumed)["result"];
  CHECK_EQ(proto::codex::ModeFromSettings(
               result["approvalPolicy"], result["sandbox"],
               result.value("approvalsReviewer", std::string()),
               result["collaborationMode"].value("mode", std::string())),
           std::string(proto::codex::kModeCustom));
}

int main(int argc, char** argv) {
  const std::string fixtures = argc > 1 ? argv[1] : "tests/fixtures";

  TestUtfRoundTrip();
  TestCatalog();
  TestClearCommand();
  TestRangeMap();
  TestFullTextForFile();
  TestBlockAtAndNavigation();
  TestControlCharactersNeverReachTheBuffer();
  TestErrorNavigationAndFirstLine();
  TestInterruptLeavesAMark();
  TestSessionEndedKeepsStderr();
  TestSignInRequiredBlock();
  TestConfigHomeNamedInBlocks();
  TestResolveConfigHome();
  TestToolResultsSitBehindTheirCall();
  TestBookmarksSurviveCollapsing();
  TestBookmarkIntoCollapsedBlock();
  TestBookmarksPersist();
  TestFindSearchesCollapsedBlocks();
  TestNextLinkSkipsFoldedText();
  TestLinksInText();
  TestFileRefsInText();
  TestDecodeTextFile();
  TestCodeInText();
  TestCodeInTranscript();
  TestTablesInText();
  TestTableJumps();
  TestTableMoves();
  TestTablesInTranscript();
  TestListsInText();
  TestListsInTranscript();
  TestHeadingsInText();
  TestHeadingsInTranscript();
  TestRateLimitParsing();
  TestUsageResponseParsing();
  TestResetToSayPicksShortestUnlessExhausted();
  TestLongResetToSayIsTheWeekUnlessAlreadySaid();
  TestInitializeResponseParsing();
  TestPermissionModeSwitch();
  TestPortModeCycleMatchesClaude();
  TestArguments();
  TestSessionOrdinals();
  TestMergeRecentFolders();
  TestSettings();
  TestSettingsWrite();
  TestSettingsProjects();
  TestToneWave();
  TestUpdateRules();
  TestPermissionModeReports();
  TestPendingPrompts();
  TestCodexSteers();
  TestPermissionModeTracker();
  TestRefusedModeIsSkipped();
  TestAnsweringModel();
  TestTranslatorModelAndTurn();
  TestUsageParsing();
  TestContextTokensParsing();
  TestClearResetsContext();
  TestClearTakesNewSessionId();
  TestNewlinesAreOneCharacter();
  TestAnsiEscapesAreStripped();
  TestToolPathsAreShortened();
  TestProjectLinksBecomeRelativePaths();
  TestEditAndWriteSayWhatChanged();
  TestOwnInstructionsStayOutOfTranscript();
  TestPlanApproval();
  TestPlanReadsAsTextAndFollowsPermission();
  TestResumedPlanReadsTheApprovedPlan();
  TestResumedReturnedPlanReadsThePlanFile();
  TestResumedPlanFollowsAnEdit();
  TestPermissionTextMatchesTranscript();
  TestFailedToolResultReadsLikeAnError();
  TestEmptyBlocksAreDropped();
  TestSpeakerPrefix();
  TestHeadingMarks();
  TestSubagentSpeaker();
  TestSubagentNumberingAfterResume();
  TestPermissionFromSubagentNamed();
  TestCodexSubagentSpeaker();
  TestCodexSubagentNickname();
  TestSummariesAreOneLine();
  TestShapelessToolsReadAsText();
  TestAskUserQuestionRoundTrip();
  TestQuestionsReadAsText();
  TestSessionPickIgnoresMtime();
  TestProjectConversations();
  TestClaudeProjectFolders();
  TestCodexThreadPage();
  TestCodexThreadFolders();
  TestSessionSummaryFindsTheHumanPrompt();
  TestHistoryRestore();
  TestSessionFilePath();
  TestProgramFind();
  TestProjectKey();
  TestFixtureBasic(fixtures);
  TestFixtureDenied(fixtures);
  TestFixtureClaudeNoAuth(fixtures);
  TestClaudeSignInUrl();
  TestFixtureThinking(fixtures);
  TestFixtureDisk(fixtures);
  TestCodexModes();
  TestCodexElicitation();
  TestCodexExecpolicyAmendment();
  TestElicitationForm();
  TestClaudeElicitation();
  TestFormBlocksSitInsideTheirCall();
  TestCheckFormField();
  TestCodexFileChangeScope();
  TestCodexReviewerDenial();
  TestClaudeBackgroundTasks();
  TestClaudeBackgroundMoved();
  TestClaudeShellTaskIds();
  TestCodexBackgroundTasks();
  TestCodexFailedTurnError();
  TestBackgroundText();
  TestClaudeSessionPermissions();
  TestClaudeReasonBlockedPath();
  TestClaudeProjectPermissions();
  TestClaudeSessionScope();
  TestCodexFixtureMulti(fixtures);
  TestCodexFixtureEdit(fixtures);
  TestCodexFixtureAsk(fixtures);
  TestCodexFixtureInterrupt(fixtures);
  TestCodexFixtureReasoning(fixtures);
  TestCodexFixtureNoAuth(fixtures);
  TestCodexFixtureResume(fixtures);
  TestPromptAnchor(fixtures);

  if (const char* corpus = std::getenv("AGENTALOUD_CORPUS")) {
    SoakOverCorpus(corpus);
  }

  std::printf("\n%d kontrol, %d zlyhani\n", gChecks, gFailures);
  return gFailures == 0 ? 0 : 1;
}
