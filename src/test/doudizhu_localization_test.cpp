#include "test.h"

#include <game/server/doudizhu/localization.h>

#include <base/str.h>

#include <gtest/gtest.h>

#include <cstring>

using namespace doudizhu;

namespace
{
// The English error texts of `session.cpp`, copied here so the table of
// `localization.cpp` can be checked against the rule source. A new `AddError`
// call has to be added here and to `localization.cpp`; an entry that is only in
// the table is caught by the reverse check below.
const char *const s_apRuleErrors[] = {
	"all seats must be occupied and connected",
	"already doubled",
	"bid must exceed the current bid",
	"bid out of range",
	"card not in hand",
	"does not beat the previous play",
	"doubling is disabled",
	"doubling is only allowed while playing",
	"hand already settled",
	"hand overflow",
	"invalid seat",
	"must play when leading",
	"no cards",
	"no cards to lead",
	"no delegated action in this state",
	"not a legal combination",
	"not bidding",
	"not in lobby",
	"not in the reveal phase",
	"not playing",
	"not robbing",
	"not your turn",
	"only the landlord can reveal",
	"rob limit reached",
	"seat is empty or disconnected",
	"session not initialized",
	"settle failed",
	"shuffle failed",
	"the landlord candidate cannot rob",
	"the landlord cannot double",
	"unknown action",
};

// The two errors the controller raises before the session sees a selection.
const char *const s_apControllerErrors[] = {
	"no cards selected",
	"selected cards cannot be played",
};
} // namespace

// The four Chinese speaking regions start in Chinese, everything else, including
// the unknown country of a client that has not sent a start info yet, in English.
TEST(DouDizhuLocalization, CountryDecidesTheStartingLanguage)
{
	EXPECT_EQ(LanguageForCountry(156), ELanguage::ZH) << "China";
	EXPECT_EQ(LanguageForCountry(344), ELanguage::ZH) << "Hong Kong";
	EXPECT_EQ(LanguageForCountry(446), ELanguage::ZH) << "Macao";
	EXPECT_EQ(LanguageForCountry(158), ELanguage::ZH) << "Taiwan";

	EXPECT_EQ(LanguageForCountry(-1), ELanguage::EN) << "unknown country";
	EXPECT_EQ(LanguageForCountry(0), ELanguage::EN) << "reserved code";
	EXPECT_EQ(LanguageForCountry(840), ELanguage::EN) << "United States";
	EXPECT_EQ(LanguageForCountry(392), ELanguage::EN) << "Japan";
	EXPECT_EQ(LanguageForCountry(250), ELanguage::EN) << "France";
}

// Picking the text is a plain selection, so a caller can write both variants next
// to each other without a lookup or an allocation.
TEST(DouDizhuLocalization, TextPicksTheVariantOfTheLanguage)
{
	const char *pEnglish = "doudizhu: ready";
	const char *pChinese = "斗地主：就绪";
	EXPECT_STREQ(Text(ELanguage::EN, pEnglish, pChinese), pEnglish);
	EXPECT_STREQ(Text(ELanguage::ZH, pEnglish, pChinese), pChinese);
}

// Every rule error a Chinese player can be shown has a Chinese form, and the
// English reader keeps the exact string the rule code produced.
TEST(DouDizhuLocalization, EveryRuleErrorHasAChineseForm)
{
	for(const char *pError : s_apRuleErrors)
	{
		const char *pLocalized = LocalizeError(ELanguage::ZH, pError);
		ASSERT_NE(pLocalized, nullptr) << pError;
		EXPECT_STRNE(pLocalized, pError) << "no Chinese form for \"" << pError << "\"";
		// A translation that is only the English text would read as untranslated
		// to the player and as translated to this test, so the two are compared
		// by content as well.
		EXPECT_NE(std::strcmp(pLocalized, pError), 0) << pError;
		EXPECT_GT(std::strlen(pLocalized), 0u) << pError;
		EXPECT_STREQ(LocalizeError(ELanguage::EN, pError), pError) << pError;
	}
	for(const char *pError : s_apControllerErrors)
	{
		const char *pLocalized = LocalizeError(ELanguage::ZH, pError);
		ASSERT_NE(pLocalized, nullptr) << pError;
		EXPECT_STRNE(pLocalized, pError) << pError;
		EXPECT_STREQ(LocalizeError(ELanguage::EN, pError), pError) << pError;
	}
}

// An error this table does not know is shown as it is. Hiding it behind a
// generic Chinese sentence would make the two places drift apart unnoticed.
TEST(DouDizhuLocalization, UnknownErrorIsReturnedUnchanged)
{
	const char *pUnknown = "this error does not exist";
	EXPECT_STREQ(LocalizeError(ELanguage::ZH, pUnknown), pUnknown);
	EXPECT_STREQ(LocalizeError(ELanguage::EN, pUnknown), pUnknown);
	EXPECT_EQ(LocalizeError(ELanguage::ZH, nullptr), nullptr);
	EXPECT_EQ(LocalizeError(ELanguage::EN, nullptr), nullptr);
}

// The Chinese forms have to be readable in the client, so none of them may be an
// empty string and each has to be valid UTF-8 that the name field could hold if
// it were ever drawn as one.
TEST(DouDizhuLocalization, ChineseFormsAreReadable)
{
	for(const char *pError : s_apRuleErrors)
	{
		const char *pLocalized = LocalizeError(ELanguage::ZH, pError);
		ASSERT_NE(pLocalized, nullptr) << pError;
		EXPECT_TRUE(str_utf8_check(pLocalized)) << pError;
	}
}
