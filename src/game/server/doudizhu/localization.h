#ifndef GAME_SERVER_DOUDIZHU_LOCALIZATION_H
#define GAME_SERVER_DOUDIZHU_LOCALIZATION_H

#include <cstdint>

namespace doudizhu
{
// The language a viewer reads the server's own Dou Dizhu texts in. It is a
// display preference of this game type, not the client's interface language:
// the 0.6 protocol carries no language field, so the server cannot read
// `cl_languagefile`. The initial value is inferred from the country the client
// reports, and a player can override it with `/lang`.
enum class ELanguage : uint8_t
{
	EN = 0,
	ZH,
};

// The one place that decides which language a reported country implies. China
// (156), Hong Kong (344), Macao (446) and Taiwan (158) start in Chinese; an
// unknown country (-1, the client default) and every other country start in
// English. It is an inference a player can override, never a claim about the
// language of their client.
ELanguage LanguageForCountry(int Country);

// Picks the text of one language. Callers write both strings next to each
// other, which keeps the two variants of a message from drifting apart.
const char *Text(ELanguage Language, const char *pEnglish, const char *pChinese);

// The Chinese form of a rule error the session produced. The rule API keeps
// returning its stable English strings, so logs, tests and the rule code stay
// language neutral; an unknown error is returned unchanged rather than hidden.
const char *LocalizeError(ELanguage Language, const char *pError);

} // namespace doudizhu

#endif
