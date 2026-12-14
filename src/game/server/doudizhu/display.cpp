#include "display.h"

#include <base/str.h>

#include <algorithm>
#include <cstdint>

namespace doudizhu
{
vec2 ReadyHeartPosition(int ViewerSeat, int Seat, int SeatCount)
{
	if(SeatCount <= 0 || Seat < 0 || Seat >= SeatCount || ViewerSeat < -1 || ViewerSeat >= SeatCount)
		return vec2(0.0f, 0.0f);
	const int Relative = RelativeSeat(Seat, ViewerSeat, SeatCount);
	float X = 0.0f;
	float Y = 0.0f;
	CLayout::SeatOffset(Relative, &X, &Y);
	return vec2(X + READY_HEART_OFFSET_X, Y + READY_HEART_OFFSET_Y);
}

vec2 ReadyHeartPositionLobby(int Seat)
{
	if(Seat < 0 || Seat >= TABLE_SEATS)
		return vec2(0.0f, 0.0f);
	float X = 0.0f;
	float Y = 0.0f;
	CLayout::LobbySeatOffset(Seat, &X, &Y);
	return vec2(X + READY_HEART_OFFSET_X, Y + READY_HEART_OFFSET_Y);
}

vec2 ReadyHeartWorldPosition(ERegion Region, int ViewerSeat, int Seat, int SeatCount)
{
	if(Region == ERegion::TABLE)
	{
		if(SeatCount <= 0 || Seat < 0 || Seat >= SeatCount || ViewerSeat < -1 || ViewerSeat >= SeatCount)
			return vec2(0.0f, 0.0f);
		return RegionOrigin(Region) + ReadyHeartPosition(ViewerSeat, Seat, SeatCount);
	}
	if(Region == ERegion::LOBBY)
	{
		if(Seat < 0 || Seat >= TABLE_SEATS)
			return vec2(0.0f, 0.0f);
		return RegionOrigin(Region) + ReadyHeartPositionLobby(Seat);
	}
	return vec2(0.0f, 0.0f);
}

CReadyHeartState ReadyHeartStateForSession(const CTableSession &Session)
{
	CReadyHeartState State;
	if(Session.State() != ESessionState::LOBBY)
		return State;
	State.m_SeatCount = Session.SeatCount();
	for(int Seat = 0; Seat < State.m_SeatCount && Seat < MAX_SEATS; Seat++)
		State.m_aReady[Seat] = Session.Seat(Seat).m_Ready;
	return State;
}

const char *CombinationText(ELanguage Language, ECombination Combination)
{
	const bool Chinese = Language == ELanguage::ZH;
	switch(Combination)
	{
	case COMBO_SINGLE: return Chinese ? "单张" : "single";
	case COMBO_PAIR: return Chinese ? "对子" : "pair";
	case COMBO_TRIO: return Chinese ? "三张" : "trio";
	case COMBO_TRIO_SINGLE: return Chinese ? "三带一" : "trio with single";
	case COMBO_TRIO_PAIR: return Chinese ? "三带二" : "trio with pair";
	case COMBO_STRAIGHT: return Chinese ? "顺子" : "straight";
	case COMBO_PAIR_STRAIGHT: return Chinese ? "连对" : "pair straight";
	case COMBO_AIRPLANE: return Chinese ? "飞机" : "airplane";
	case COMBO_AIRPLANE_SINGLE: return Chinese ? "飞机带单" : "airplane with singles";
	case COMBO_AIRPLANE_PAIR: return Chinese ? "飞机带对" : "airplane with pairs";
	case COMBO_FOUR_TWO_SINGLES: return Chinese ? "四带二" : "four with two singles";
	case COMBO_FOUR_TWO_PAIRS: return Chinese ? "四带两对" : "four with two pairs";
	case COMBO_BOMB: return Chinese ? "炸弹" : "bomb";
	case COMBO_ROCKET: return Chinese ? "火箭" : "rocket";
	case COMBO_INVALID:
	default:
		return Chinese ? "出牌" : "play";
	}
}

void FormatReadyNotice(const char *pName, int Seat, ELanguage Language, char *pOut, int OutSize)
{
	if(pOut == nullptr || OutSize <= 0)
		return;
	pOut[0] = '\0';
	const char *pSafeName = pName != nullptr ? pName : "";
	if(Language == ELanguage::ZH)
		str_format(pOut, OutSize, "%s 已准备！（座位 %d）", pSafeName, Seat);
	else
		str_format(pOut, OutSize, "%s is ready! (seat %d)", pSafeName, Seat);
}

bool NoticeUsesMultiplier(const CActionRecord &Record)
{
	switch(Record.m_Type)
	{
	case EActionType::BID:
	case EActionType::ROB:
	case EActionType::REVEAL:
	case EActionType::DOUBLE:
		return true;
	case EActionType::PLAY:
	{
		const ECombination Combination = EvaluatePlay(Record.m_Cards).m_Combination;
		return Combination == COMBO_BOMB || Combination == COMBO_ROCKET;
	}
	default:
		return false;
	}
}

void FormatTableEventNotice(const CActionRecord &Record, const char *pName, int Multiplier, ELanguage Language,
	char *pOut, int OutSize)
{
	if(pOut == nullptr || OutSize <= 0)
		return;
	pOut[0] = '\0';
	const char *pSafeName = pName != nullptr ? pName : "";
	const bool Chinese = Language == ELanguage::ZH;

	switch(Record.m_Type)
	{
	case EActionType::BID:
		if(Record.m_Value <= 0)
		{
			if(Chinese)
				str_format(pOut, OutSize, "%s 不叫。当前倍数：x%d", pSafeName, Multiplier);
			else
				str_format(pOut, OutSize, "%s passes the bid. Current multiplier: x%d", pSafeName, Multiplier);
		}
		else
		{
			if(Chinese)
				str_format(pOut, OutSize, "%s 叫 %d 分。当前倍数：x%d", pSafeName, Record.m_Value, Multiplier);
			else
				str_format(pOut, OutSize, "%s bids %d. Current multiplier: x%d", pSafeName, Record.m_Value, Multiplier);
		}
		break;
	case EActionType::ROB:
		if(Chinese)
			str_format(pOut, OutSize, "%s 抢地主。当前倍数：x%d", pSafeName, Multiplier);
		else
			str_format(pOut, OutSize, "%s robs the landlord. Current multiplier: x%d", pSafeName, Multiplier);
		break;
	case EActionType::REVEAL:
		if(Chinese)
			str_format(pOut, OutSize, "%s 明牌。当前倍数：x%d", pSafeName, Multiplier);
		else
			str_format(pOut, OutSize, "%s reveals the hand. Current multiplier: x%d", pSafeName, Multiplier);
		break;
	case EActionType::DOUBLE:
		if(Chinese)
			str_format(pOut, OutSize, "%s 加倍！仅本方底注 ×2。当前倍数：x%d", pSafeName, Multiplier);
		else
			str_format(pOut, OutSize, "%s doubles their own stake (farmer stake x2). Current multiplier: x%d", pSafeName, Multiplier);
		break;
	case EActionType::PLAY:
	{
		const ECombination Combination = EvaluatePlay(Record.m_Cards).m_Combination;
		const char *pCombo = CombinationText(Language, Combination);
		if(Combination == COMBO_BOMB || Combination == COMBO_ROCKET)
		{
			if(Chinese)
				str_format(pOut, OutSize, "%s 打出%s。当前倍数：x%d", pSafeName, pCombo, Multiplier);
			else
				str_format(pOut, OutSize, "%s plays %s. Current multiplier: x%d", pSafeName, pCombo, Multiplier);
		}
		else
		{
			if(Chinese)
				str_format(pOut, OutSize, "%s 打出%s", pSafeName, pCombo);
			else
				str_format(pOut, OutSize, "%s plays %s", pSafeName, pCombo);
		}
		break;
	}
	default:
		break;
	}
}

int SessionDisplayMultiplier(const CTableSession &Session)
{
	int64_t Multiplier = std::max(1, Session.CurrentMultiplier());
	if(Session.State() == ESessionState::BIDDING)
	{
		const int64_t Highest = std::max(1, Session.HighestBid());
		const int64_t Cap = std::max(1, Session.Config().m_MaxMultiplier);
		Multiplier = std::min(Multiplier * Highest, Cap);
	}
	return static_cast<int>(Multiplier);
}

CNoticeScan ScanNoticeActions(const CNoticeCursor &Cursor, int HandIndex, ESessionState State, int HistorySize)
{
	const int ClampedSize = std::max(0, HistorySize);
	CNoticeScan Scan;
	Scan.m_NextHandIndex = HandIndex;
	if(ClampedSize == 0)
	{
		Scan.m_NextActionCount = 0;
		return Scan;
	}
	if(HandIndex == Cursor.m_HandIndex && ClampedSize >= Cursor.m_ActionCount)
	{
		Scan.m_Begin = Cursor.m_ActionCount;
		Scan.m_End = ClampedSize;
		Scan.m_NextActionCount = ClampedSize;
		return Scan;
	}
	if(HandIndex == Cursor.m_HandIndex && ClampedSize < Cursor.m_ActionCount)
	{
		// The history of the same hand was reset (a redeal): scan the new list.
		Scan.m_Begin = 0;
		Scan.m_End = ClampedSize;
		Scan.m_NextActionCount = ClampedSize;
		return Scan;
	}
	if(HandIndex == Cursor.m_HandIndex + 1 && State == ESessionState::SETTLING && Cursor.m_ActionCount <= ClampedSize)
	{
		// The hand just settled: HandIndex moved ahead while its action history
		// is still intact. Announce only the tail that has not been seen yet.
		Scan.m_Begin = Cursor.m_ActionCount;
		Scan.m_End = ClampedSize;
		Scan.m_NextActionCount = ClampedSize;
		return Scan;
	}
	// Any other hand jump or shrinking history belongs to a different list: sync
	// to the end rather than replaying actions that were already announced.
	Scan.m_Begin = ClampedSize;
	Scan.m_End = ClampedSize;
	Scan.m_NextActionCount = ClampedSize;
	return Scan;
}

} // namespace doudizhu
