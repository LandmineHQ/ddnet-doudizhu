#include "localization.h"

#include <cstring>

namespace doudizhu
{
namespace
{
// ISO 3166-1 numeric codes of the countries and regions that start in Chinese.
// The numbers are the ones the client sends in its start info, the same values
// `data/languages/index.txt` uses beside its language entries.
constexpr int COUNTRY_CHINA = 156;
constexpr int COUNTRY_HONG_KONG = 344;
constexpr int COUNTRY_MACAO = 446;
constexpr int COUNTRY_TAIWAN = 158;

struct CErrorTranslation
{
	const char *m_pEnglish;
	const char *m_pChinese;
};

// Every `AddError` text of `session.cpp`, plus the two errors the controller
// raises before the session sees the selection. The list is exhaustive on
// purpose: an error that is missing here would reach a Chinese player in
// English, and a test compares the list against the rule source.
const CErrorTranslation s_aErrorTranslations[] = {
	{"all seats must be occupied and connected", "三个座位都需有玩家在线"},
	{"already doubled", "本局已经加倍"},
	{"bid must exceed the current bid", "叫分必须高于当前叫分"},
	{"bid out of range", "叫分超出范围"},
	{"card not in hand", "手牌中没有这张牌"},
	{"does not beat the previous play", "牌型压不过上一手"},
	{"doubling is disabled", "本房间未开启加倍"},
	{"doubling is only allowed while playing", "只能在出牌阶段加倍"},
	{"hand already settled", "本局已经结算"},
	{"hand overflow", "手牌数量超出上限"},
	{"invalid seat", "座位无效"},
	{"must play when leading", "首出必须出牌"},
	{"no cards", "没有可出的牌"},
	{"no cards selected", "尚未选择卡牌"},
	{"no cards to lead", "没有可出的牌"},
	{"no delegated action in this state", "当前阶段没有可执行的托管动作"},
	{"not a legal combination", "不是合法的牌型"},
	{"not bidding", "当前不是叫分阶段"},
	{"not in lobby", "当前不在大厅"},
	{"not in the reveal phase", "当前不是明牌阶段"},
	{"not playing", "当前不是出牌阶段"},
	{"not robbing", "当前不是抢地主阶段"},
	{"not your turn", "还没有轮到你"},
	{"only the landlord can reveal", "只有地主可以明牌"},
	{"rob limit reached", "抢地主次数已用完"},
	{"seat is empty or disconnected", "座位为空或玩家已离线"},
	{"selected cards cannot be played", "选中的牌无法出牌"},
	{"session not initialized", "牌局尚未初始化"},
	{"settle failed", "结算失败"},
	{"shuffle failed", "洗牌失败"},
	{"the landlord candidate cannot rob", "地主候选人不能抢地主"},
	{"the landlord cannot double", "地主不能加倍"},
	{"unknown action", "未知操作"},
};
} // namespace

ELanguage LanguageForCountry(int Country)
{
	switch(Country)
	{
	case COUNTRY_CHINA:
	case COUNTRY_HONG_KONG:
	case COUNTRY_MACAO:
	case COUNTRY_TAIWAN:
		return ELanguage::ZH;
	default:
		return ELanguage::EN;
	}
}

const char *Text(ELanguage Language, const char *pEnglish, const char *pChinese)
{
	return Language == ELanguage::ZH ? pChinese : pEnglish;
}

const char *LocalizeError(ELanguage Language, const char *pError)
{
	if(pError == nullptr || Language != ELanguage::ZH)
		return pError;
	for(const CErrorTranslation &Translation : s_aErrorTranslations)
	{
		if(strcmp(Translation.m_pEnglish, pError) == 0)
			return Translation.m_pChinese;
	}
	// A rule error this table does not know is shown as it is. Inventing a
	// Chinese sentence would hide that the two places drifted apart.
	return pError;
}

} // namespace doudizhu
