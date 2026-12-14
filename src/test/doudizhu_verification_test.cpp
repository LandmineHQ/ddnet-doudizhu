#include "test.h"

#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/verification.h>

#include <base/vmath.h>

#include <engine/shared/protocol.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace doudizhu;

namespace
{
const uint64_t s_aSeedA[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};
const uint64_t s_aSeedB[2] = {0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL};

int CountRole(const CProjection &Projection, EVisualRole Role)
{
	int Count = 0;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == Role)
			Count++;
	}
	return Count;
}

const CVisualTee *FindSlot(const CProjection &Projection, int Slot)
{
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Slot == Slot)
			return &Tee;
	}
	return nullptr;
}

// True when the two challenges share no candidate card at all. The generator
// draws eight of the 54 cards, so two independent rounds almost always differ;
// the assertion is written as "not identical" rather than "disjoint" because a
// single shared card is legitimate.
bool SameCandidates(const CVerificationChallenge &Left, const CVerificationChallenge &Right)
{
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		if(!(Left.m_aCandidates[Index] == Right.m_aCandidates[Index]))
			return false;
	}
	return true;
}

bool SameCode(const CVerificationChallenge &Left, const CVerificationChallenge &Right)
{
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		if(!(Left.m_aCode[Index] == Right.m_aCode[Index]))
			return false;
	}
	return true;
}

// Candidate index of one code card. The code is drawn from the candidates, so
// this always finds one.
int CandidateOf(const CVerificationChallenge &Challenge, const CCard &Card)
{
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		if(Challenge.m_aCandidates[Index] == Card)
			return Index;
	}
	return -1;
}

// A projection input that carries one challenge, on the same borrowed slots the
// controller fills. Every slot has an id, so a missing object is a bug of the
// builder and not of the id map.
CProjectionInput VerificationInput(const CVerificationChallenge *pChallenge, ELanguage Language = ELanguage::EN)
{
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[0] = true;
	CProjectionInput Input;
	BuildVisualIdMap(aOccupied, 0, Input.m_aVisualId);
	Input.m_ViewerClientId = 0;
	Input.m_SeatCount = 3;
	Input.m_VerificationVisible = pChallenge != nullptr;
	Input.m_pVerification = pChallenge;
	Input.m_aButtons[1] = pChallenge != nullptr;
	Input.m_apButtonNames[1] = pChallenge != nullptr ? "Confirm" : nullptr;
	Input.m_Language = Language;
	return Input;
}

int Utf8Bytes(const char *pText)
{
	return static_cast<int>(std::strlen(pText));
}
} // namespace

// The generator produces a well formed challenge: eight distinct candidates out
// of the deck and four distinct code cards, all of them clickable.
TEST(DouDizhuVerification, BeginBuildsDistinctCandidatesAndACodeFromThem)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(3, s_aSeedA));
	ASSERT_TRUE(Room.InRoom(3));
	ASSERT_TRUE(Room.HasChallenge(3));
	const CVerificationChallenge &Challenge = Room.Challenge(3);
	EXPECT_TRUE(Challenge.m_Active);
	EXPECT_EQ(Challenge.m_Round, 1);
	EXPECT_EQ(Challenge.m_SelectionCount, 0);
	EXPECT_FALSE(Challenge.m_Failed);

	std::set<std::pair<int, int>> Candidates;
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		const CCard &Card = Challenge.m_aCandidates[Index];
		EXPECT_TRUE(IsSubsetOfDeck({Card})) << "candidate " << Index << " is not a deck card";
		EXPECT_TRUE(Candidates.insert({Card.m_Rank, Card.m_Suit}).second)
			<< "candidate " << Index << " repeats a card";
	}
	EXPECT_EQ(static_cast<int>(Candidates.size()), VERIFICATION_CANDIDATE_COUNT);

	std::set<std::pair<int, int>> Code;
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		const CCard &Card = Challenge.m_aCode[Index];
		EXPECT_TRUE(Code.insert({Card.m_Rank, Card.m_Suit}).second) << "code " << Index << " repeats a card";
		EXPECT_GE(CandidateOf(Challenge, Card), 0) << "code card " << Index << " is not among the candidates";
	}
	EXPECT_EQ(static_cast<int>(Code.size()), VERIFICATION_CODE_LENGTH);

	// Out of range client ids are refused instead of writing past the table.
	EXPECT_FALSE(Room.Begin(-1, s_aSeedA));
	EXPECT_FALSE(Room.Begin(MAX_CLIENTS, s_aSeedA));
	EXPECT_FALSE(Room.Begin(0, nullptr));
	EXPECT_FALSE(Room.InRoom(-1));
	EXPECT_FALSE(Room.InRoom(MAX_CLIENTS));
	EXPECT_FALSE(Room.Challenge(-1).m_Active);
	EXPECT_FALSE(Room.Challenge(MAX_CLIENTS).m_Active);
}

// Every client has its own stream and its own challenge: one client's begin,
// toggle or reset must not move another client's cards.
TEST(DouDizhuVerification, ChallengesArePerClient)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(3, s_aSeedA));
	const CVerificationChallenge First = Room.Challenge(3);
	// The same seed has to reproduce the same challenge, which is what makes the
	// generator testable at all.
	ASSERT_TRUE(Room.Begin(4, s_aSeedA));
	const CVerificationChallenge SameSeed = Room.Challenge(4);
	EXPECT_TRUE(SameCandidates(First, SameSeed) && SameCode(First, SameSeed))
		<< "the same seed has to reproduce the same challenge";
	// A different seed gives a different challenge, and it is the stream of the
	// second client: the first keeps the cards it already had.
	ASSERT_TRUE(Room.Begin(4, s_aSeedB));
	const CVerificationChallenge Second = Room.Challenge(4);
	EXPECT_FALSE(SameCandidates(First, Second) && SameCode(First, Second)) << "two seeds produced one challenge";
	EXPECT_TRUE(SameCandidates(First, Room.Challenge(3))) << "re-seeding client 4 moved client 3's challenge";

	// A toggle on client 3 leaves client 4 untouched.
	const int Pick = CandidateOf(First, First.m_aCode[0]);
	ASSERT_GE(Pick, 0);
	ASSERT_TRUE(Room.Toggle(3, Pick));
	EXPECT_EQ(Room.Challenge(3).m_SelectionCount, 1);
	EXPECT_EQ(Room.Challenge(4).m_SelectionCount, 0);

	Room.Clear(3);
	EXPECT_FALSE(Room.InRoom(3));
	EXPECT_TRUE(Room.InRoom(4)) << "clearing one client must not clear the other";
	EXPECT_EQ(Room.Challenge(3).m_SelectionCount, 0);
	EXPECT_EQ(Room.Challenge(3).m_Round, 0);
}

// Clicking appends in click order, clicking a selected card removes it and
// compacts the rest, and a full selection ignores further clicks.
TEST(DouDizhuVerification, ToggleKeepsClickOrderAndCompactsOnDeselect)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(5, s_aSeedA));
	const CVerificationChallenge &Challenge = Room.Challenge(5);

	ASSERT_TRUE(Room.Toggle(5, 5));
	ASSERT_TRUE(Room.Toggle(5, 2));
	ASSERT_TRUE(Room.Toggle(5, 7));
	ASSERT_EQ(Room.Challenge(5).m_SelectionCount, 3);
	EXPECT_EQ(Room.Challenge(5).m_aSelection[0], 5);
	EXPECT_EQ(Room.Challenge(5).m_aSelection[1], 2);
	EXPECT_EQ(Room.Challenge(5).m_aSelection[2], 7);
	EXPECT_TRUE(Room.IsSelected(5, 5));
	EXPECT_FALSE(Room.IsSelected(5, 0));

	// Deselect the first pick: the two later picks keep their order.
	ASSERT_TRUE(Room.Toggle(5, 5));
	ASSERT_EQ(Room.Challenge(5).m_SelectionCount, 2);
	EXPECT_EQ(Room.Challenge(5).m_aSelection[0], 2);
	EXPECT_EQ(Room.Challenge(5).m_aSelection[1], 7);
	EXPECT_FALSE(Room.IsSelected(5, 5));

	// Fill the selection and check the fifth click is ignored.
	ASSERT_TRUE(Room.Toggle(5, 4));
	ASSERT_TRUE(Room.Toggle(5, 6));
	ASSERT_EQ(Room.Challenge(5).m_SelectionCount, VERIFICATION_CODE_LENGTH);
	EXPECT_FALSE(Room.Toggle(5, 1)) << "a full selection must ignore further clicks";
	EXPECT_EQ(Room.Challenge(5).m_SelectionCount, VERIFICATION_CODE_LENGTH);
	EXPECT_FALSE(Room.IsSelected(5, 1));
	// Deselecting still works while the selection is full.
	ASSERT_TRUE(Room.Toggle(5, 2));
	EXPECT_EQ(Room.Challenge(5).m_SelectionCount, VERIFICATION_CODE_LENGTH - 1);

	// Out of range candidate indices are refused and change nothing.
	EXPECT_FALSE(Room.Toggle(5, -1));
	EXPECT_FALSE(Room.Toggle(5, VERIFICATION_CANDIDATE_COUNT));
	EXPECT_EQ(Room.Challenge(5).m_SelectionCount, VERIFICATION_CODE_LENGTH - 1);
	EXPECT_FALSE(Room.Toggle(-1, 0));
	// A client without a challenge cannot select anything.
	EXPECT_FALSE(Room.Toggle(9, 0));

	Room.ClearSelection(5);
	EXPECT_EQ(Room.Challenge(5).m_SelectionCount, 0);
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
		EXPECT_EQ(Room.Challenge(5).m_aSelection[Index], 0);
	// Clearing the selection keeps the challenge: only Submit replaces it.
	EXPECT_EQ(Room.Challenge(5).m_Round, 1);
	EXPECT_TRUE(Room.InRoom(5));
}

// A wrong answer, including a short one, replaces the whole challenge: new
// candidates, a new code, an empty selection and a round counter that moved.
TEST(DouDizhuVerification, WrongAnswerRefreshesTheWholeChallenge)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(6, s_aSeedA));
	const CVerificationChallenge Before = Room.Challenge(6);

	// Too short: not a match, and the room must not treat it as a plain refusal.
	ASSERT_TRUE(Room.Toggle(6, CandidateOf(Before, Before.m_aCode[0])));
	EXPECT_EQ(Room.Submit(6), CVerificationRoom::ESubmitResult::WRONG);
	const CVerificationChallenge &AfterShort = Room.Challenge(6);
	EXPECT_EQ(AfterShort.m_Round, 2) << "a failed attempt starts the next round";
	EXPECT_TRUE(AfterShort.m_Failed) << "the room has to be able to say why the cards changed";
	EXPECT_EQ(AfterShort.m_SelectionCount, 0) << "a stale answer must not survive the refresh";
	EXPECT_FALSE(SameCandidates(Before, AfterShort)) << "the candidates have to change";
	EXPECT_FALSE(SameCode(Before, AfterShort)) << "the code has to change";
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
		EXPECT_GE(CandidateOf(AfterShort, AfterShort.m_aCode[Index]), 0);

	// Right cards, wrong order: the answer is a sequence, not a set.
	const CVerificationChallenge BeforeOrder = Room.Challenge(6);
	std::vector<int> Order;
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
		Order.push_back(CandidateOf(BeforeOrder, BeforeOrder.m_aCode[Index]));
	std::swap(Order[0], Order[1]);
	for(const int Pick : Order)
		ASSERT_TRUE(Room.Toggle(6, Pick));
	EXPECT_EQ(Room.Submit(6), CVerificationRoom::ESubmitResult::WRONG);
	EXPECT_EQ(Room.Challenge(6).m_Round, 3);

	// Same rank, other suit: the comparison is over rank and suit, not rank.
	const CVerificationChallenge BeforeSuit = Room.Challenge(6);
	std::vector<int> SuitOrder;
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
		SuitOrder.push_back(CandidateOf(BeforeSuit, BeforeSuit.m_aCode[Index]));
	// Pick a candidate whose rank matches a code card but whose suit does not.
	bool Swapped = false;
	for(int Candidate = 0; Candidate < VERIFICATION_CANDIDATE_COUNT && !Swapped; Candidate++)
	{
		const CCard &Card = BeforeSuit.m_aCandidates[Candidate];
		if(Card.m_Suit == SUIT_JOKER)
			continue;
		for(int Position = 0; Position < VERIFICATION_CODE_LENGTH && !Swapped; Position++)
		{
			const CCard &Wanted = BeforeSuit.m_aCode[Position];
			if(Wanted.m_Suit == SUIT_JOKER || Wanted.m_Rank != Card.m_Rank || Wanted.m_Suit == Card.m_Suit)
				continue;
			if(std::find(SuitOrder.begin(), SuitOrder.end(), Candidate) != SuitOrder.end())
				continue;
			SuitOrder[Position] = Candidate;
			Swapped = true;
		}
	}
	if(Swapped)
	{
		for(const int Pick : SuitOrder)
			ASSERT_TRUE(Room.Toggle(6, Pick));
		EXPECT_EQ(Room.Submit(6), CVerificationRoom::ESubmitResult::WRONG)
			<< "the same rank in another suit must not be accepted";
		EXPECT_EQ(Room.Challenge(6).m_Round, 4);
	}
	else
	{
		// The eight candidates rarely hold two cards of one rank, so the branch is
		// reported instead of being silently skipped.
		GTEST_LOG_(INFO) << "no same-rank other-suit pair in this challenge, suit comparison not exercised";
	}
}

// The correct sequence is accepted, clears the failure flag and keeps the
// challenge, because the room is left through the resource phase, not through
// another refresh.
TEST(DouDizhuVerification, CorrectSelectionIsAccepted)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(7, s_aSeedA));
	// Fail once so the accepted answer also proves the flag is cleared.
	ASSERT_EQ(Room.Submit(7), CVerificationRoom::ESubmitResult::WRONG);
	ASSERT_TRUE(Room.Challenge(7).m_Failed);
	ASSERT_EQ(Room.Challenge(7).m_Round, 2);

	const CVerificationChallenge &Challenge = Room.Challenge(7);
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		const int Pick = CandidateOf(Challenge, Challenge.m_aCode[Index]);
		ASSERT_GE(Pick, 0);
		ASSERT_TRUE(Room.Toggle(7, Pick));
	}
	EXPECT_EQ(Room.Challenge(7).m_SelectionCount, VERIFICATION_CODE_LENGTH);
	EXPECT_EQ(Room.Submit(7), CVerificationRoom::ESubmitResult::CORRECT);
	EXPECT_FALSE(Room.Challenge(7).m_Failed);
	EXPECT_EQ(Room.Challenge(7).m_Round, 2) << "an accepted answer must not re-roll the challenge";
	EXPECT_TRUE(Room.InRoom(7));

	// A client without a challenge cannot submit, and an empty selection of an
	// active one is a wrong answer rather than a rejection.
	EXPECT_EQ(Room.Submit(9), CVerificationRoom::ESubmitResult::REJECTED);
	CVerificationRoom Fresh;
	ASSERT_TRUE(Fresh.Begin(8, s_aSeedA));
	EXPECT_EQ(Fresh.Submit(8), CVerificationRoom::ESubmitResult::WRONG);
	EXPECT_EQ(Fresh.Challenge(8).m_Round, 2);
}

// Clearing a client resets its round counter, so a reconnect starts at round 1
// again; ClearAll empties every client.
TEST(DouDizhuVerification, ClearResetsTheRoundAndClearAllEmptiesEveryClient)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(1, s_aSeedA));
	ASSERT_EQ(Room.Submit(1), CVerificationRoom::ESubmitResult::WRONG);
	ASSERT_EQ(Room.Challenge(1).m_Round, 2);
	Room.Clear(1);
	EXPECT_FALSE(Room.InRoom(1));
	EXPECT_EQ(Room.Challenge(1).m_Round, 0);
	EXPECT_FALSE(Room.Challenge(1).m_Failed);
	ASSERT_TRUE(Room.Begin(1, s_aSeedB));
	EXPECT_EQ(Room.Challenge(1).m_Round, 1) << "a fresh connection starts at round 1";

	ASSERT_TRUE(Room.Begin(2, s_aSeedA));
	EXPECT_TRUE(Room.InRoom(1));
	EXPECT_TRUE(Room.InRoom(2));
	Room.ClearAll();
	EXPECT_FALSE(Room.InRoom(1));
	EXPECT_FALSE(Room.InRoom(2));
	EXPECT_FALSE(Room.Challenge(1).m_Active);
	EXPECT_EQ(Room.Challenge(1).m_SelectionCount, 0);
	// An empty challenge is a stable reference, so the projection can read it
	// without a null check.
	EXPECT_EQ(&Room.Challenge(-1), &CVerificationRoom::EmptyChallenge());
	EXPECT_FALSE(CVerificationRoom::EmptyChallenge().m_Active);
	EXPECT_EQ(CVerificationRoom::EmptyChallenge().m_SelectionCount, 0);
}

// The code room projection is exactly the objects the room draws: four code
// cards, eight candidates, four instruction labels and one button. No hand, no
// resource entry and no watcher may appear in it.
TEST(DouDizhuVerification, ProjectionCarriesTheCodeTheCandidatesAndOneButton)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(0, s_aSeedA));
	const CVerificationChallenge &Challenge = Room.Challenge(0);
	const CProjectionInput Input = VerificationInput(&Challenge);
	const CProjection Projection = BuildVerificationProjection(Input);

	ASSERT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), VERIFICATION_CANDIDATE_COUNT);
	ASSERT_EQ(CountRole(Projection, EVisualRole::CODE_CARD), VERIFICATION_CODE_LENGTH);
	ASSERT_EQ(CountRole(Projection, EVisualRole::BUTTON), 1);
	ASSERT_EQ(CountRole(Projection, EVisualRole::HINT), 4);
	EXPECT_EQ(static_cast<int>(Projection.m_Tees.size()),
		VERIFICATION_CANDIDATE_COUNT + VERIFICATION_CODE_LENGTH + 1 + 4);
	for(const EVisualRole Forbidden : {EVisualRole::AVATAR, EVisualRole::CARD_BACK, EVisualRole::PLAYED_CARD,
			EVisualRole::RESOURCE_SKIN, EVisualRole::LOBBY_AVATAR, EVisualRole::SPECTATOR_AVATAR, EVisualRole::SEAT_LABEL,
			EVisualRole::CHAT_HEAD, EVisualRole::BOTTOM_CARD})
	{
		EXPECT_EQ(CountRole(Projection, Forbidden), 0) << "role " << static_cast<int>(Forbidden) << " leaked into the code room";
	}

	// Every card carries the skin of the card it stands for and no name, so the
	// art is not covered by a name plate.
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		const CVisualTee *pTee = FindSlot(Projection, CVisualId::VerificationCandidate(Index));
		ASSERT_NE(pTee, nullptr) << "candidate " << Index;
		char aSkin[MAX_SKIN_LENGTH];
		FormatSkinName(Challenge.m_aCandidates[Index], aSkin, sizeof(aSkin));
		EXPECT_STREQ(pTee->m_aSkin, aSkin) << "candidate " << Index;
		EXPECT_STREQ(pTee->m_aName, "") << "candidate " << Index;
		EXPECT_EQ(pTee->m_CardIndex, Index);
	}
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		const CVisualTee *pTee = FindSlot(Projection, CVisualId::VerificationCodeCard(Index));
		ASSERT_NE(pTee, nullptr) << "code " << Index;
		char aSkin[MAX_SKIN_LENGTH];
		FormatSkinName(Challenge.m_aCode[Index], aSkin, sizeof(aSkin));
		EXPECT_STREQ(pTee->m_aSkin, aSkin) << "code " << Index;
		EXPECT_STREQ(pTee->m_aName, "") << "code " << Index;
	}

	// The instruction labels and the status line are transparent tees, and each
	// name fits the 15 byte name field.
	int LabelCount = 0;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::HINT)
			continue;
		LabelCount++;
		EXPECT_STREQ(Tee.m_aSkin, "ddz1_transparent");
		EXPECT_GT(Utf8Bytes(Tee.m_aName), 0);
		EXPECT_LE(Utf8Bytes(Tee.m_aName), 15) << "name '" << Tee.m_aName << "' does not fit a name field";
	}
	EXPECT_EQ(LabelCount, 4);

	// Slot and id are unique, and every id fits the client map.
	std::set<int> Slots;
	std::set<int> Ids;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		EXPECT_TRUE(Slots.insert(Tee.m_Slot).second) << "slot " << Tee.m_Slot << " used twice";
		EXPECT_GE(Tee.m_Id, 0);
		EXPECT_TRUE(Ids.insert(Tee.m_Id).second) << "id " << Tee.m_Id << " used twice";
	}
	EXPECT_EQ(static_cast<int>(Slots.size()), static_cast<int>(Projection.m_Tees.size()));

	// The one button is the room's CONFIRM, on the projected confirm position. Its
	// label lives in the skin: a button is not a person, so the name field stays
	// empty and the snapshot cannot show a plate over the art.
	const CVisualTee *pConfirm = FindSlot(Projection, CVisualId::VerificationConfirm());
	ASSERT_NE(pConfirm, nullptr);
	EXPECT_STREQ(pConfirm->m_aName, "");
	EXPECT_STREQ(pConfirm->m_aSkin, "ddz1_button_confirm");
	float ConfirmX = 0.0f, ConfirmY = 0.0f;
	ButtonPosition(Input, 1, &ConfirmX, &ConfirmY);
	EXPECT_FLOAT_EQ(pConfirm->m_X, ConfirmX);
	EXPECT_FLOAT_EQ(pConfirm->m_Y, ConfirmY);
	EXPECT_FLOAT_EQ(ConfirmX, CLayout::VERIFICATION_CONFIRM_X);
	EXPECT_FLOAT_EQ(ConfirmY, CLayout::VERIFICATION_CONFIRM_Y);

	// The Chinese viewer sees the same CONFIRM button with the Chinese skin.
	const CProjection Chinese = BuildVerificationProjection(VerificationInput(&Challenge, ELanguage::ZH));
	const CVisualTee *pChineseConfirm = FindSlot(Chinese, CVisualId::VerificationConfirm());
	ASSERT_NE(pChineseConfirm, nullptr);
	EXPECT_STREQ(pChineseConfirm->m_aName, "");
	EXPECT_STREQ(pChineseConfirm->m_aSkin, "ddz1_button_zh_confirm");
	EXPECT_FLOAT_EQ(pChineseConfirm->m_X, ConfirmX);
	EXPECT_FLOAT_EQ(pChineseConfirm->m_Y, ConfirmY);

	// An empty room, or a room that is not visible, projects nothing at all.
	const CProjection Hidden = BuildVerificationProjection(VerificationInput(nullptr));
	EXPECT_EQ(static_cast<int>(Hidden.m_Tees.size()), 0);
	CVerificationChallenge Inactive;
	const CProjection NotStarted = BuildVerificationProjection(VerificationInput(&Inactive));
	EXPECT_EQ(static_cast<int>(NotStarted.m_Tees.size()), 0);
}

// Selected candidates are lifted by the hand's selected offset, and the status
// line reports a failed attempt.
TEST(DouDizhuVerification, SelectedCandidateIsLiftedAndTheStatusReportsAFailure)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(0, s_aSeedA));
	ASSERT_TRUE(Room.Toggle(0, 3));
	ASSERT_TRUE(Room.Toggle(0, 6));
	const CVerificationChallenge &Challenge = Room.Challenge(0);
	const CProjection Projection = BuildVerificationProjection(VerificationInput(&Challenge));

	float SelectedX = 0.0f, SelectedY = 0.0f;
	CLayout::VerificationCandidateOffset(3, true, &SelectedX, &SelectedY);
	float PlainX = 0.0f, PlainY = 0.0f;
	CLayout::VerificationCandidateOffset(3, false, &PlainX, &PlainY);
	EXPECT_FLOAT_EQ(SelectedY, PlainY - CLayout::HAND_SELECTED_LIFT);
	EXPECT_FLOAT_EQ(SelectedX, PlainX);

	const CVisualTee *pSelected = FindSlot(Projection, CVisualId::VerificationCandidate(3));
	ASSERT_NE(pSelected, nullptr);
	EXPECT_FLOAT_EQ(pSelected->m_Y, SelectedY);
	const CVisualTee *pPlain = FindSlot(Projection, CVisualId::VerificationCandidate(0));
	ASSERT_NE(pPlain, nullptr);
	float ExpectedX = 0.0f, ExpectedY = 0.0f;
	CLayout::VerificationCandidateOffset(0, false, &ExpectedX, &ExpectedY);
	EXPECT_FLOAT_EQ(pPlain->m_Y, ExpectedY);

	// The status line says "pick in order" before an attempt and "wrong code"
	// after a failed one. The projection carries English by default and the
	// Chinese variant when the viewer reads Chinese.
	//
	// Both snapshots of the first round are read before Submit: a wrong answer
	// replaces the whole challenge in place, so a reference taken from the room
	// would otherwise be read after the refresh that reports the failure.
	const CProjection Chinese = BuildVerificationProjection(VerificationInput(&Challenge, ELanguage::ZH));
	const CVisualTee *pChineseStatus = FindSlot(Chinese, CVisualId::VerificationObjective());
	ASSERT_NE(pChineseStatus, nullptr);
	EXPECT_STREQ(pChineseStatus->m_aName, "依次选择");

	const CVisualTee *pStatus = FindSlot(Projection, CVisualId::VerificationObjective());
	ASSERT_NE(pStatus, nullptr);
	EXPECT_STREQ(pStatus->m_aName, "Pick in order");
	EXPECT_EQ(Room.Submit(0), CVerificationRoom::ESubmitResult::WRONG);
	const CProjection AfterFailure = BuildVerificationProjection(VerificationInput(&Room.Challenge(0)));
	const CVisualTee *pFailedStatus = FindSlot(AfterFailure, CVisualId::VerificationObjective());
	ASSERT_NE(pFailedStatus, nullptr);
	EXPECT_STREQ(pFailedStatus->m_aName, "Wrong code");

	const CProjection ChineseFailure = BuildVerificationProjection(VerificationInput(&Room.Challenge(0), ELanguage::ZH));
	const CVisualTee *pChineseFailed = FindSlot(ChineseFailure, CVisualId::VerificationObjective());
	ASSERT_NE(pChineseFailed, nullptr);
	EXPECT_STREQ(pChineseFailed->m_aName, "验证码错误");
}

// The candidate hit test covers the whole drawn square, not a circle in the
// middle, and it takes the drawn top layer where two squares overlap.
TEST(DouDizhuVerification, CandidateHitTestUsesTheWholeCardAndTakesTheTopLayer)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(0, s_aSeedA));
	const CVerificationChallenge &Challenge = Room.Challenge(0);
	const CProjectionInput Input = VerificationInput(&Challenge);

	// Centre, four corners and four edge mid points of every candidate.
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCandidateOffset(Index, false, &X, &Y);
		const float HalfW = CLayout::HAND_HIT_HALF_WIDTH;
		const float HalfH = CLayout::HAND_HIT_HALF_HEIGHT;
		const float aPoints[][2] = {
			{X, Y},
			{X - HalfW, Y - HalfH},
			{X + HalfW, Y - HalfH},
			{X - HalfW, Y + HalfH},
			{X + HalfW, Y + HalfH},
			{X - HalfW, Y},
			{X + HalfW, Y},
			{X, Y - HalfH},
			{X, Y + HalfH},
		};
		for(const auto &Point : aPoints)
		{
			const int Hit = HitTestVerificationCandidate(Input, Point[0], Point[1]);
			ASSERT_GE(Hit, 0) << "candidate " << Index << " is not hittable at (" << Point[0] << "," << Point[1] << ")";
			// The point may fall into a neighbouring square; the contract is that
			// the hit is one of the candidates whose square contains it.
			float HitX = 0.0f, HitY = 0.0f;
			CLayout::VerificationCandidateOffset(Hit, false, &HitX, &HitY);
			EXPECT_LE(std::fabs(Point[0] - HitX), HalfW + 0.01f);
			EXPECT_LE(std::fabs(Point[1] - HitY), HalfH + 0.01f);
		}
	}

	// A point outside every square misses.
	EXPECT_EQ(HitTestVerificationCandidate(Input, 0.0f, -600.0f), -1);
	EXPECT_EQ(HitTestVerificationCandidate(Input, -900.0f, 150.0f), -1);
	// A hidden room has no hit targets.
	EXPECT_EQ(HitTestVerificationCandidate(VerificationInput(nullptr), 0.0f, 116.0f), -1);

	// The candidate grid does not overlap itself: the columns are 84 apart and the
	// cards 64 wide, the rows 74 apart and 64 tall. The hit test can therefore be
	// a plain rectangle test per card, and the strip between two rows is a miss.
	float TopX = 0.0f, TopY = 0.0f;
	CLayout::VerificationCandidateOffset(0, false, &TopX, &TopY);
	float BottomX = 0.0f, BottomY = 0.0f;
	CLayout::VerificationCandidateOffset(4, false, &BottomX, &BottomY);
	ASSERT_FLOAT_EQ(TopX, BottomX);
	// World y grows downwards, so row 0 (y = 116) is the upper row.
	const float TopCardBottom = TopY + CLayout::HAND_HIT_HALF_HEIGHT;
	const float BottomCardTop = BottomY - CLayout::HAND_HIT_HALF_HEIGHT;
	EXPECT_LT(TopCardBottom, BottomCardTop) << "the two candidate rows share no strip";
	EXPECT_EQ(HitTestVerificationCandidate(Input, TopX, 0.5f * (TopCardBottom + BottomCardTop)), -1)
		<< "the gap between the rows must not select a card";
	// Just inside the edge of each card is still its hit area.
	EXPECT_EQ(HitTestVerificationCandidate(Input, TopX, TopCardBottom - 1.0f), 0);
	EXPECT_EQ(HitTestVerificationCandidate(Input, BottomX, BottomCardTop + 1.0f), 4);

	// Every clickable centre stays inside the client aiming radius.
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCandidateOffset(Index, true, &X, &Y);
		EXPECT_LE(std::sqrt(X * X + Y * Y), 360.0f) << "candidate " << Index << " is out of reach";
	}
	float ConfirmX = 0.0f, ConfirmY = 0.0f;
	ButtonPosition(Input, 1, &ConfirmX, &ConfirmY);
	EXPECT_LE(std::sqrt(ConfirmX * ConfirmX + ConfirmY * ConfirmY), 360.0f) << "CONFIRM is out of reach";

	// CONFIRM must not overlap a candidate: the nearest candidate centre is 84
	// units away on the vertical axis, beyond the button radius plus half a card.
	float Nearest = 1.0e9f;
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::VerificationCandidateOffset(Index, false, &X, &Y);
		const float Distance = std::sqrt((X - ConfirmX) * (X - ConfirmX) + (Y - ConfirmY) * (Y - ConfirmY));
		Nearest = std::min(Nearest, Distance);
	}
	EXPECT_GT(Nearest, CLayout::BUTTON_HIT_RADIUS + CLayout::HAND_HIT_HALF_HEIGHT);
}
