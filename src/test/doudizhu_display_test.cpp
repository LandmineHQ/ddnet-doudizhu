#include "test.h"

#include <game/server/doudizhu/display.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/regions.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <gtest/gtest.h>

#include <cstring>
#include <initializer_list>

using namespace doudizhu;

namespace
{
const uint64_t s_aSeed[2] = {0x13579BDF2468ACE0ULL, 0x0FACEB00C1234567ULL};

CConfig FastConfig()
{
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 2;
	Config.m_RobTicks = 2;
	Config.m_RevealTicks = 2;
	Config.m_PlayTicks = 2;
	Config.m_SettleTicks = 2;
	return Config;
}

CCardList Cards(std::initializer_list<int> Ranks)
{
	CCardList Result;
	int aUsed[4] = {0};
	for(const int Rank : Ranks)
	{
		if(Rank >= RANK_BLACK_JOKER)
		{
			Result.push_back({(uint8_t)Rank, (uint8_t)SUIT_JOKER});
			continue;
		}
		const int Suit = aUsed[Rank % 4]++ % 4;
		Result.push_back({(uint8_t)Rank, (uint8_t)Suit});
	}
	return Result;
}

CActionRecord PlayRecord(const CCardList &Play)
{
	CActionRecord Record;
	Record.m_Seat = 0;
	Record.m_Type = EActionType::PLAY;
	Record.m_Cards = Play;
	return Record;
}

void ExpectVec(const vec2 &Actual, float X, float Y)
{
	EXPECT_NEAR(Actual.x, X, 0.001f);
	EXPECT_NEAR(Actual.y, Y, 0.001f);
}
} // namespace

TEST(DouDizhuDisplay, ReadyHeartPositionsFollowViewerAndRegion)
{
	// Spectators see the authoritative seat positions.
	ExpectVec(ReadyHeartPosition(-1, 0, 3), 48.0f, -52.0f);
	ExpectVec(ReadyHeartPosition(-1, 1, 3), 228.0f, -312.0f);
	ExpectVec(ReadyHeartPosition(-1, 2, 3), -132.0f, -312.0f);

	// Seated viewers see the same three hearts rotated with their own seat.
	ExpectVec(ReadyHeartPosition(0, 0, 3), 48.0f, -52.0f);
	ExpectVec(ReadyHeartPosition(0, 1, 3), 228.0f, -312.0f);
	ExpectVec(ReadyHeartPosition(0, 2, 3), -132.0f, -312.0f);
	ExpectVec(ReadyHeartPosition(1, 0, 3), -132.0f, -312.0f);
	ExpectVec(ReadyHeartPosition(1, 1, 3), 48.0f, -52.0f);
	ExpectVec(ReadyHeartPosition(1, 2, 3), 228.0f, -312.0f);

	// The lobby thumbnail uses its own three fixed seat positions.
	ExpectVec(ReadyHeartPositionLobby(0), -102.0f, -257.0f);
	ExpectVec(ReadyHeartPositionLobby(1), 198.0f, -257.0f);
	ExpectVec(ReadyHeartPositionLobby(2), 48.0f, -302.0f);

	// World positions add the region anchor.
	ExpectVec(ReadyHeartWorldPosition(ERegion::TABLE, -1, 1, 3), TABLE_ORIGIN.x + 228.0f, TABLE_ORIGIN.y - 312.0f);
	ExpectVec(ReadyHeartWorldPosition(ERegion::LOBBY, -1, 1, 3), LOBBY_ORIGIN.x + 198.0f, LOBBY_ORIGIN.y - 257.0f);

	// Invalid seats and non-heart regions have no position.
	ExpectVec(ReadyHeartPosition(-1, 3, 3), 0.0f, 0.0f);
	ExpectVec(ReadyHeartPosition(-1, -1, 3), 0.0f, 0.0f);
	ExpectVec(ReadyHeartPositionLobby(3), 0.0f, 0.0f);
	ExpectVec(ReadyHeartWorldPosition(ERegion::RESOURCE, -1, 0, 3), 0.0f, 0.0f);

	// Hearts follow m_Ready and exist only in LOBBY; bots are ready automatically.
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	CReadyHeartState State = ReadyHeartStateForSession(Session);
	EXPECT_EQ(State.m_SeatCount, 3);
	EXPECT_FALSE(State.m_aReady[0]);
	EXPECT_FALSE(State.m_aReady[1]);
	EXPECT_FALSE(State.m_aReady[2]);

	ASSERT_TRUE(Session.SetSeatClient(0, 100));
	ASSERT_TRUE(Session.Ready(0));
	State = ReadyHeartStateForSession(Session);
	EXPECT_TRUE(State.m_aReady[0]);
	EXPECT_FALSE(State.m_aReady[1]);

	Session.SetBot(1, true);
	State = ReadyHeartStateForSession(Session);
	EXPECT_TRUE(State.m_aReady[1]) << "an AI seat is ready without pressing Ready";

	ASSERT_TRUE(Session.SetSeatClient(2, 102));
	ASSERT_TRUE(Session.Ready(2));
	EXPECT_EQ(Session.State(), ESessionState::DEALING);
	State = ReadyHeartStateForSession(Session);
	EXPECT_EQ(State.m_SeatCount, 0);
	for(int Seat = 0; Seat < MAX_SEATS; Seat++)
		EXPECT_FALSE(State.m_aReady[Seat]) << "hearts disappear once the hand is dealt";

	char aBuf[128];
	FormatReadyNotice("Alice", 0, ELanguage::EN, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice is ready! (seat 0)");
	FormatReadyNotice("Alice", 0, ELanguage::ZH, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice 已准备！（座位 0）");
}

TEST(DouDizhuDisplay, TableComboTranslations)
{
	const auto CheckCombo = [](const CCardList &PlayCards, ECombination ExpectedCombo, const char *pEnglish, const char *pChinese) {
		const CPlay Play = EvaluatePlay(PlayCards);
		ASSERT_EQ(Play.m_Combination, ExpectedCombo);
		EXPECT_STREQ(CombinationText(ELanguage::EN, ExpectedCombo), pEnglish);
		EXPECT_STREQ(CombinationText(ELanguage::ZH, ExpectedCombo), pChinese);
	};
	CheckCombo(Cards({RANK_THREE, RANK_THREE}), COMBO_PAIR, "pair", "对子");
	CheckCombo(Cards({RANK_FOUR, RANK_FOUR, RANK_FOUR}), COMBO_TRIO, "trio", "三张");
	CheckCombo(Cards({RANK_FIVE, RANK_FIVE, RANK_FIVE, RANK_SEVEN}), COMBO_TRIO_SINGLE, "trio with single", "三带一");
	CheckCombo(Cards({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN}), COMBO_STRAIGHT, "straight", "顺子");
	CheckCombo(Cards({RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FIVE, RANK_FIVE}), COMBO_PAIR_STRAIGHT,
		"pair straight", "连对");
	CheckCombo(Cards({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR}), COMBO_AIRPLANE, "airplane", "飞机");
	CheckCombo(Cards({RANK_SIX, RANK_SIX, RANK_SIX, RANK_SIX}), COMBO_BOMB, "bomb", "炸弹");
	CheckCombo(Cards({RANK_BLACK_JOKER, RANK_RED_JOKER}), COMBO_ROCKET, "rocket", "火箭");

	EXPECT_STREQ(CombinationText(ELanguage::EN, COMBO_INVALID), "play");
	EXPECT_STREQ(CombinationText(ELanguage::ZH, COMBO_INVALID), "出牌");

	const CActionRecord Pair = PlayRecord(Cards({RANK_THREE, RANK_THREE}));
	char aBuf[256];
	EXPECT_FALSE(NoticeUsesMultiplier(Pair));
	FormatTableEventNotice(Pair, "Alice", 1, ELanguage::EN, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice plays pair");
	FormatTableEventNotice(Pair, "Alice", 1, ELanguage::ZH, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice 打出对子");

	const CActionRecord Bomb = PlayRecord(Cards({RANK_SIX, RANK_SIX, RANK_SIX, RANK_SIX}));
	EXPECT_TRUE(NoticeUsesMultiplier(Bomb));
	FormatTableEventNotice(Bomb, "Alice", 16, ELanguage::EN, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice plays bomb. Current multiplier: x16");
	FormatTableEventNotice(Bomb, "Alice", 16, ELanguage::ZH, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Alice 打出炸弹。当前倍数：x16");
}

TEST(DouDizhuDisplay, MultiplierNoticeFarmerDouble)
{
	CActionRecord Double;
	Double.m_Seat = 1;
	Double.m_Type = EActionType::DOUBLE;
	EXPECT_TRUE(NoticeUsesMultiplier(Double));

	char aBuf[256];
	FormatTableEventNotice(Double, "Bob", 6, ELanguage::EN, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Bob doubles their own stake (farmer stake x2). Current multiplier: x6");
	FormatTableEventNotice(Double, "Bob", 6, ELanguage::ZH, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Bob 加倍！仅本方底注 ×2。当前倍数：x6");
	EXPECT_NE(std::strstr(aBuf, "本方底注"), nullptr);
	EXPECT_EQ(std::strstr(aBuf, "x12"), nullptr);

	CActionRecord BidPass;
	BidPass.m_Seat = 2;
	BidPass.m_Type = EActionType::BID;
	BidPass.m_Value = 0;
	EXPECT_TRUE(NoticeUsesMultiplier(BidPass));
	FormatTableEventNotice(BidPass, "Bob", 3, ELanguage::EN, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Bob passes the bid. Current multiplier: x3");
	FormatTableEventNotice(BidPass, "Bob", 3, ELanguage::ZH, aBuf, sizeof(aBuf));
	EXPECT_STREQ(aBuf, "Bob 不叫。当前倍数：x3");

	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 200 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		ASSERT_TRUE(Session.Ready(Seat));
	int Guard = 0;
	while(Session.State() != ESessionState::BIDDING && Guard++ < 100)
		Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);

	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 2));
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);
	EXPECT_EQ(Session.CurrentMultiplier(), 1);
	EXPECT_EQ(SessionDisplayMultiplier(Session), 2);
	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 3));
	ASSERT_EQ(Session.State(), ESessionState::ROBBING);
	EXPECT_EQ(Session.CurrentMultiplier(), 3);
	EXPECT_EQ(SessionDisplayMultiplier(Session), 3);
}

TEST(DouDizhuDisplay, NoticeCursorSkipsSettledHistoryTail)
{
	// Same hand grows: only the new tail is scanned.
	CNoticeCursor Cursor;
	Cursor.m_HandIndex = 4;
	Cursor.m_ActionCount = 2;
	CNoticeScan Scan = ScanNoticeActions(Cursor, 4, ESessionState::BIDDING, 5);
	EXPECT_EQ(Scan.m_Begin, 2);
	EXPECT_EQ(Scan.m_End, 5);
	EXPECT_EQ(Scan.m_NextHandIndex, 4);
	EXPECT_EQ(Scan.m_NextActionCount, 5);

	// Empty history resyncs when a fresh hand starts.
	Scan = ScanNoticeActions(Cursor, 0, ESessionState::LOBBY, 0);
	EXPECT_EQ(Scan.m_Begin, 0);
	EXPECT_EQ(Scan.m_End, 0);
	EXPECT_EQ(Scan.m_NextHandIndex, 0);
	EXPECT_EQ(Scan.m_NextActionCount, 0);

	// Settling bumps HandIndex before the history is cleared: scan only the tail.
	Cursor.m_HandIndex = 4;
	Cursor.m_ActionCount = 6;
	Scan = ScanNoticeActions(Cursor, 5, ESessionState::SETTLING, 7);
	EXPECT_EQ(Scan.m_Begin, 6);
	EXPECT_EQ(Scan.m_End, 7);
	EXPECT_EQ(Scan.m_NextHandIndex, 5);
	EXPECT_EQ(Scan.m_NextActionCount, 7);

	// After the hand returned to LOBBY and history was cleared, the next hand starts cleanly.
	Cursor.m_HandIndex = Scan.m_NextHandIndex;
	Cursor.m_ActionCount = Scan.m_NextActionCount;
	Scan = ScanNoticeActions(Cursor, 5, ESessionState::LOBBY, 0);
	EXPECT_EQ(Scan.m_Begin, 0);
	EXPECT_EQ(Scan.m_End, 0);
	EXPECT_EQ(Scan.m_NextActionCount, 0);
	Cursor.m_HandIndex = Scan.m_NextHandIndex;
	Cursor.m_ActionCount = Scan.m_NextActionCount;
	Scan = ScanNoticeActions(Cursor, 5, ESessionState::BIDDING, 2);
	EXPECT_EQ(Scan.m_Begin, 0);
	EXPECT_EQ(Scan.m_End, 2);
	EXPECT_EQ(Scan.m_NextActionCount, 2);

	// A redeal keeps HandIndex but resets a shorter history: scan from the start.
	Cursor.m_HandIndex = 5;
	Cursor.m_ActionCount = 4;
	Scan = ScanNoticeActions(Cursor, 5, ESessionState::BIDDING, 1);
	EXPECT_EQ(Scan.m_Begin, 0);
	EXPECT_EQ(Scan.m_End, 1);
	EXPECT_EQ(Scan.m_NextActionCount, 1);

	// Any other cross-hand jump must not replay stale history.
	Cursor.m_HandIndex = 2;
	Cursor.m_ActionCount = 3;
	Scan = ScanNoticeActions(Cursor, 9, ESessionState::PLAYING, 10);
	EXPECT_EQ(Scan.m_Begin, 10);
	EXPECT_EQ(Scan.m_End, 10);
	EXPECT_EQ(Scan.m_NextHandIndex, 9);
	EXPECT_EQ(Scan.m_NextActionCount, 10);
}
