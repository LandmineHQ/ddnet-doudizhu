#include <game/mapitems.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>
#include <game/server/doudizhu/sound.h>

#include <gtest/gtest.h>

#include <set>
#include <string>

// The sound set is a contract between three things that cannot see each other at
// compile time: the enum in sound.h, the `MAPITEMTYPE_SOUND` items the map
// generator writes, and the raw `.opus` files under `data/sounds/doudizhu`. The
// static assertions below pin the first half of that contract; test_audio.py
// pins the file half and the order against `make_map.SOUND_MANIFEST`.

static_assert(sizeof(CMapItemSound) == 20, "CMapItemSound is five ints");
static_assert(sizeof(CMapItemLayerSounds) == 40, "CMapItemLayerSounds is ten ints");
static_assert(sizeof(CSoundSource) == 52, "CSoundSource is thirteen ints");
// The rotation of the six background tracks rides on one sound envelope per
// track set, so the two structures that carry it are pinned here as well: the
// generator writes them by hand and a size mismatch would silence the music
// instead of failing a build.
static_assert(sizeof(CMapItemEnvelope) == 52, "CMapItemEnvelope is thirteen ints");
static_assert(sizeof(CEnvPoint) == 24, "CEnvPoint is six ints");
static_assert(doudizhu::NUM_SOUNDS <= static_cast<int>(MAX_MAPSOUNDS), "the client cannot load that many sounds");
static_assert(doudizhu::NUM_SOUNDS == 31, "update the manifest, the generator and the map together");

using doudizhu::ESound;
using doudizhu::SoundForAction;
using doudizhu::SoundForPlay;
using doudizhu::SoundForSeatSettlement;
using doudizhu::SoundName;

namespace
{
// One bid record, so the action tests read as the action they describe.
doudizhu::CActionRecord BidRecord(int Value)
{
	doudizhu::CActionRecord Record;
	Record.m_Type = doudizhu::EActionType::BID;
	Record.m_Value = Value;
	return Record;
}

doudizhu::CActionRecord ActionRecord(doudizhu::EActionType Type)
{
	doudizhu::CActionRecord Record;
	Record.m_Type = Type;
	return Record;
}

// Builds cards by rank with automatic suit assignment, the same helper the rules
// tests use, so a case reads as the hand it describes.
doudizhu::CCardList Cards(std::initializer_list<int> Ranks)
{
	doudizhu::CCardList Result;
	int aUsed[4] = {0};
	for(const int Rank : Ranks)
	{
		if(Rank >= doudizhu::RANK_BLACK_JOKER)
		{
			Result.push_back({(uint8_t)Rank, (uint8_t)doudizhu::SUIT_JOKER});
			continue;
		}
		const int Suit = aUsed[Rank % 4]++ % 4;
		Result.push_back({(uint8_t)Rank, (uint8_t)Suit});
	}
	return Result;
}

doudizhu::CActionRecord PlayRecord(std::initializer_list<int> Ranks)
{
	doudizhu::CActionRecord Record;
	Record.m_Type = doudizhu::EActionType::PLAY;
	Record.m_Cards = Cards(Ranks);
	return Record;
}
} // namespace

TEST(DouDizhuSound, EverySoundHasAUniqueNonEmptyName)
{
	std::set<std::string> Names;
	for(int Index = 0; Index < doudizhu::NUM_SOUNDS; Index++)
	{
		const char *pName = SoundName(static_cast<ESound>(Index));
		ASSERT_NE(pName, nullptr) << "sound " << Index;
		const std::string Name(pName);
		EXPECT_FALSE(Name.empty()) << "sound " << Index;
		EXPECT_TRUE(Names.insert(Name).second) << "duplicate sound name " << Name;
	}
	// The manifest is dense: no gap between BGM and the event cues is allowed,
	// because the map writes one item per index. EXPECT_STREQ is required here:
	// the names are string literals at two different addresses, so comparing the
	// pointers would only check that both sides point somewhere.
	EXPECT_STREQ(SoundName(ESound::BGM_CALM), "bgm_calm");
	EXPECT_STREQ(SoundName(ESound::BGM_LOBBY), "bgm_lobby");
	EXPECT_STREQ(SoundName(ESound::BGM_TABLE), "bgm_table");
	EXPECT_STREQ(SoundName(ESound::BGM_CALM_MIDI), "bgm_calm_midi");
	EXPECT_STREQ(SoundName(ESound::BGM_LOBBY_MIDI), "bgm_lobby_midi");
	EXPECT_STREQ(SoundName(ESound::BGM_TABLE_MIDI), "bgm_table_midi");
	EXPECT_STREQ(SoundName(ESound::UI_CLICK), "ui_click");
	EXPECT_STREQ(SoundName(ESound::RESULT_LOSE), "result_lose");
}

TEST(DouDizhuSound, OutOfRangeNamesAreEmpty)
{
	EXPECT_STREQ(SoundName(ESound::COUNT), "");
	EXPECT_STREQ(SoundName(static_cast<ESound>(-1)), "");
	EXPECT_STREQ(SoundName(static_cast<ESound>(doudizhu::NUM_SOUNDS + 5)), "");
}

TEST(DouDizhuSound, BackgroundTrackPredicateMatchesTheSixLoops)
{
	// The six loops are the three remix tracks and their three MIDI counterparts,
	// and they are the first six entries so the map can walk them as a prefix.
	for(int Index = 0; Index < 6; Index++)
		EXPECT_TRUE(doudizhu::IsBackgroundTrack(static_cast<ESound>(Index))) << "sound " << Index;
	EXPECT_EQ(static_cast<int>(ESound::BGM_CALM_MIDI), 3);
	EXPECT_EQ(static_cast<int>(ESound::BGM_LOBBY_MIDI), 4);
	EXPECT_EQ(static_cast<int>(ESound::BGM_TABLE_MIDI), 5);
	EXPECT_EQ(static_cast<int>(ESound::UI_CLICK), 6);
	for(int Index = static_cast<int>(ESound::UI_CLICK); Index < doudizhu::NUM_SOUNDS; Index++)
		EXPECT_FALSE(doudizhu::IsBackgroundTrack(static_cast<ESound>(Index))) << "sound " << Index;
}

TEST(DouDizhuSound, PlayCueFollowsTheCombination)
{
	// The three plays that change the stake or the shape of the table are their
	// own cue; everything else is a card landing.
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_ROCKET), ESound::PLAY_ROCKET);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_BOMB), ESound::PLAY_BOMB);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_AIRPLANE), ESound::PLAY_AIRPLANE);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_AIRPLANE_SINGLE), ESound::PLAY_AIRPLANE);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_AIRPLANE_PAIR), ESound::PLAY_AIRPLANE);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_STRAIGHT), ESound::PLAY_STRAIGHT);
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_PAIR_STRAIGHT), ESound::PLAY_STRAIGHT);
	for(const doudizhu::ECombination Combo : {doudizhu::COMBO_SINGLE, doudizhu::COMBO_PAIR, doudizhu::COMBO_TRIO,
		    doudizhu::COMBO_TRIO_SINGLE, doudizhu::COMBO_TRIO_PAIR, doudizhu::COMBO_FOUR_TWO_SINGLES,
		    doudizhu::COMBO_FOUR_TWO_PAIRS})
	{
		EXPECT_EQ(SoundForPlay(Combo), ESound::PLAY_CARD) << "combination " << static_cast<int>(Combo);
	}
	// An unrecognized play is rejected by the session, so the only reachable
	// meaning of the invalid combination is "this did not work".
	EXPECT_EQ(SoundForPlay(doudizhu::COMBO_INVALID), ESound::UI_INVALID);
}

TEST(DouDizhuSound, BidCuesFollowTheBidValue)
{
	EXPECT_EQ(SoundForAction(BidRecord(0)), static_cast<int>(ESound::BID_PASS));
	EXPECT_EQ(SoundForAction(BidRecord(1)), static_cast<int>(ESound::BID_1));
	EXPECT_EQ(SoundForAction(BidRecord(2)), static_cast<int>(ESound::BID_2));
	EXPECT_EQ(SoundForAction(BidRecord(3)), static_cast<int>(ESound::BID_3));
	// The session never records a bid above three, but a caller that builds a
	// record by hand must still get the highest cue instead of a silent one.
	EXPECT_EQ(SoundForAction(BidRecord(4)), static_cast<int>(ESound::BID_3));
}

TEST(DouDizhuSound, NonBidActionsMapToTheirOwnCue)
{
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::ROB)), static_cast<int>(ESound::ROB_LANDLORD));
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::DECLINE_ROB)), static_cast<int>(ESound::BID_PASS));
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::REVEAL)), static_cast<int>(ESound::DOUBLE_STAKE));
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::DOUBLE)), static_cast<int>(ESound::DOUBLE_STAKE));
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::PASS)), static_cast<int>(ESound::PLAY_PASS));
	// READY is a seat becoming part of the table, which has its own cue at the
	// call site; the history replay must not add a second one.
	EXPECT_EQ(SoundForAction(ActionRecord(doudizhu::EActionType::READY)), -1);
}

TEST(DouDizhuSound, PlayRecordsAreClassifiedByTheirCards)
{
	using namespace doudizhu;
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE})), static_cast<int>(ESound::PLAY_CARD));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_THREE})), static_cast<int>(ESound::PLAY_CARD));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_THREE, RANK_THREE})), static_cast<int>(ESound::PLAY_CARD));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_FOUR, RANK_FIVE, RANK_SIX, RANK_SEVEN})),
		static_cast<int>(ESound::PLAY_STRAIGHT));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FIVE, RANK_FIVE})),
		static_cast<int>(ESound::PLAY_STRAIGHT));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_THREE, RANK_THREE, RANK_FOUR, RANK_FOUR, RANK_FOUR})),
		static_cast<int>(ESound::PLAY_AIRPLANE));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_THREE, RANK_THREE, RANK_THREE, RANK_THREE})),
		static_cast<int>(ESound::PLAY_BOMB));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_KING, RANK_ACE})),
		static_cast<int>(ESound::PLAY_STRAIGHT));
	EXPECT_EQ(SoundForAction(PlayRecord({RANK_TWO, RANK_TWO})), static_cast<int>(ESound::PLAY_CARD));
}

TEST(DouDizhuSound, SettlementCueSidesWithTheSeat)
{
	doudizhu::CSettleResult LandlordWon;
	LandlordWon.m_Valid = true;
	LandlordWon.m_LandlordWon = true;
	LandlordWon.m_LandlordSeat = 1;
	for(int Seat = 0; Seat < 3; Seat++)
		EXPECT_EQ(SoundForSeatSettlement(LandlordWon, Seat), Seat == 1 ? ESound::RESULT_WIN : ESound::RESULT_LOSE)
			<< "landlord win, seat " << Seat;

	doudizhu::CSettleResult FarmersWon;
	FarmersWon.m_Valid = true;
	FarmersWon.m_LandlordWon = false;
	FarmersWon.m_LandlordSeat = 2;
	for(int Seat = 0; Seat < 3; Seat++)
		EXPECT_EQ(SoundForSeatSettlement(FarmersWon, Seat), Seat == 2 ? ESound::RESULT_LOSE : ESound::RESULT_WIN)
			<< "farmer win, seat " << Seat;

	// An invalid result has no winner, so every seat hears the same thing. The
	// caller in the controller already skips it; this pins the fallback.
	doudizhu::CSettleResult Invalid;
	EXPECT_EQ(SoundForSeatSettlement(Invalid, 0), ESound::RESULT_LOSE);
	EXPECT_EQ(SoundForSeatSettlement(Invalid, 1), ESound::RESULT_LOSE);
	EXPECT_EQ(SoundForSeatSettlement(Invalid, 2), ESound::RESULT_LOSE);

	// A seat outside the table is still answerable, because a caller that loops
	// over MAX_SEATS instead of SeatCount must not read garbage.
	EXPECT_EQ(SoundForSeatSettlement(LandlordWon, -1), ESound::RESULT_LOSE);
	EXPECT_EQ(SoundForSeatSettlement(LandlordWon, 3), ESound::RESULT_LOSE);
}
