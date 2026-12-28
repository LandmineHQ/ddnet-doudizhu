#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/input.h>
#include <game/server/doudizhu/points.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/regions.h>
#include <game/server/doudizhu/resources.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>
#include <game/server/doudizhu/verification.h>

#include <base/str.h>
#include <base/vmath.h>

#include <engine/shared/protocol.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace doudizhu;

namespace
{
const uint64_t s_aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};

CConfig FastConfig()
{
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BottomRevealTicks = 2;
	Config.m_BidTicks = 4;
	Config.m_RobTicks = 4;
	Config.m_RevealTicks = 4;
	Config.m_PlayTicks = 4;
	Config.m_SettleTicks = 2;
	return Config;
}

// Drives a deterministic session to the playing phase so the projection has
// real hands, a landlord, a bottom card set and a last play slot. With Reveal
// set, the landlord accepts the reveal, which makes its whole hand public.
void StartPlaying(CTableSession &Session, bool Reveal = false)
{
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 100 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << aError;
	}
	// Deal, then bid 3 so the bidding ends immediately and no rob round starts
	// from an ambiguous highest bid.
	int Guard = 0;
	while(Session.State() == ESessionState::LOBBY || Session.State() == ESessionState::DEALING)
	{
		ASSERT_LT(++Guard, 100) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);
	char aError[128] = "";
	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 3, aError, sizeof(aError))) << aError;

	// Decline every rob turn, if robbing is reached at all.
	Guard = 0;
	while(Session.State() == ESessionState::ROBBING)
	{
		ASSERT_LT(++Guard, 20) << "stuck robbing";
		ASSERT_TRUE(Session.DeclineRob(Session.ActingSeat(), aError, sizeof(aError))) << aError;
	}
	Guard = 0;
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
	{
		ASSERT_LT(++Guard, 200) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	if(Session.State() == ESessionState::REVEAL)
	{
		if(Reveal)
		{
			ASSERT_TRUE(Session.Reveal(Session.LandlordSeat(), aError, sizeof(aError))) << aError;
		}
		else
		{
			ASSERT_TRUE(Session.DeclineReveal(aError, sizeof(aError))) << aError;
		}
	}

	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
	EXPECT_EQ(Session.Seat(Session.LandlordSeat()).m_Revealed, Reveal);
}

// Local mirror of the projection input so a test can point the projection at
// stable storage without copying the whole controller.
struct CTestInput
{
	CProjectionInput m_Input;
	bool m_aSelected[MAX_HAND_CARDS] = {};
	int m_aLookTargetSeat[MAX_SEATS] = {-1, -1, -1, -1};

	CTestInput()
	{
		m_Input.m_pSelected = m_aSelected;
		m_Input.m_pLookTargetSeat = m_aLookTargetSeat;
		m_Input.m_VisibleHandCards = 6;
		m_Input.m_SeatCount = 3;
		// Mirror the controller: the slot map is derived from the set of client
		// ids that hold a player. Ids 0..2 are the three table seats here, so a
		// projected object never collides with one of them.
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = aOccupied[1] = aOccupied[2] = true;
		BuildVisualIdMap(aOccupied, -1, m_Input.m_aVisualId);
		// Relative seat 0 keeps the viewer's real client id, as the controller
		// does; the two opponents are projected objects with a mapped id.
		m_Input.m_aAvatarId[0] = 0;
		m_Input.m_aAvatarId[1] = m_Input.m_aVisualId[CVisualId::Avatar(1)];
		m_Input.m_aAvatarId[2] = m_Input.m_aVisualId[CVisualId::Avatar(2)];
		m_Input.m_aAvatarId[3] = -1;
	}

	// Mirrors what the controller does each snapshot: the public last play and
	// the bottom card list are wired in from the session, because the projection
	// never reads them itself. The bottom list is handed over unconditionally;
	// the projection is what refuses to read it before the landlord exists.
	void SyncWithSession(const CTableSession &Session)
	{
		m_Input.m_ActingSeat = Session.ActingSeat();
		m_Input.m_pLastPlayCards = &Session.LastPlay().m_Cards;
		m_Input.m_LastPlaySeat = Session.LastPlaySeat();
		// The animation clocks are session ticks, not server ticks, so a test that
		// checks a movement has to pass the same values the controller passes.
		m_Input.m_SessionTick = Session.TickCount();
		m_Input.m_StateStartTick = Session.StateStartTick();
		m_Input.m_LastPlayTick = Session.LastPlayTick();
		m_Input.m_pBottomCards = &Session.BottomCards();
		m_Input.m_LandlordAssignedTick = Session.LandlordAssignedTick();
		m_Input.m_BottomDeliveredTick = Session.BottomDeliveredTick();
	}
};

int CountRole(const CProjection &Projection, EVisualRole Role)
{
	return static_cast<int>(std::count_if(Projection.m_Tees.begin(), Projection.m_Tees.end(),
		[Role](const CVisualTee &Tee) { return Tee.m_Role == Role; }));
}

// A lobby switch is a BUTTON that belongs to a seat, unlike the phase buttons of
// the viewer's own row, which carry m_Seat == -1.
int CountSeatToggles(const CProjection &Projection)
{
	return static_cast<int>(std::count_if(Projection.m_Tees.begin(), Projection.m_Tees.end(),
		[](const CVisualTee &Tee) { return Tee.m_Role == EVisualRole::BUTTON && Tee.m_Seat >= 0; }));
}

const CVisualTee *FindAvatar(const CProjection &Projection, int RelativeSeat)
{
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::AVATAR && Tee.m_RelativeSeat == RelativeSeat)
			return &Tee;
	}
	return nullptr;
}

std::vector<int> HandCardIndices(const CProjection &Projection)
{
	std::vector<int> Indices;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::CARD_FACE)
			Indices.push_back(Tee.m_CardIndex);
	}
	std::sort(Indices.begin(), Indices.end());
	return Indices;
}

// Distance from a point to the nearest point of a card's hit square. A value of
// zero means the point is inside. Used to prove that the enlarged card region
// still stays clear of the circular regions of buttons and switches.
float CardSquareDistance(float CardX, float CardY, float X, float Y)
{
	const float DX = std::max(0.0f, std::fabs(X - CardX) - CLayout::HAND_HIT_HALF_WIDTH);
	const float DY = std::max(0.0f, std::fabs(Y - CardY) - CLayout::HAND_HIT_HALF_HEIGHT);
	return std::sqrt(DX * DX + DY * DY);
}

// The drawn body of a projected tee is 64 units square, anchored at its centre.
constexpr float TEE_BODY_SIZE = 64.0f;
static_assert(CLayout::HAND_HIT_HALF_WIDTH * 2.0f == TEE_BODY_SIZE, "a card hit square must match the drawn body");
static_assert(CLayout::HAND_HIT_HALF_HEIGHT * 2.0f == TEE_BODY_SIZE, "a card hit square must match the drawn body");
} // namespace

// The rotation must be a permutation of the seats for every viewer, and a
// viewer always sees itself at relative seat zero.
TEST(DouDizhuPresentation, RelativeSeatIsAPermutation)
{
	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		std::set<int> Seen;
		for(int Seat = 0; Seat < 3; Seat++)
			Seen.insert(RelativeSeat(Seat, Viewer, 3));
		EXPECT_EQ(Seen.size(), 3u);
		EXPECT_EQ(*Seen.begin(), 0);
		EXPECT_EQ(*Seen.rbegin(), 2);
		EXPECT_EQ(RelativeSeat(Viewer, Viewer, 3), 0);
	}
	// Negative seats have no projection.
	EXPECT_EQ(RelativeSeat(-1, 0, 3), -1);
}

// The frozen layout contract: relative seat 0 is the viewer at the origin,
// relative seat 1 is to the right, relative seat 2 is to the left.
TEST(DouDizhuPresentation, SeatLayoutContract)
{
	float X = 0.0f, Y = 0.0f;
	CLayout::SeatOffset(0, &X, &Y);
	EXPECT_FLOAT_EQ(X, CLayout::OWN_X);
	EXPECT_FLOAT_EQ(Y, CLayout::OWN_Y);

	CLayout::SeatOffset(1, &X, &Y);
	EXPECT_GT(X, 0.0f);
	EXPECT_FLOAT_EQ(X, CLayout::OTHER_RIGHT_X);

	CLayout::SeatOffset(2, &X, &Y);
	EXPECT_LT(X, 0.0f);
	EXPECT_FLOAT_EQ(X, CLayout::OTHER_LEFT_X);

	// Every projected object has to stay inside the client aiming distance,
	// otherwise the player cannot put the cursor on it.
	const float aOffsets[][2] = {
		{CLayout::OWN_X, CLayout::OWN_Y},
		{CLayout::OTHER_RIGHT_X, CLayout::OTHER_Y},
		{CLayout::OTHER_LEFT_X, CLayout::OTHER_Y},
	};
	for(const auto &Offset : aOffsets)
		EXPECT_LT(std::sqrt(Offset[0] * Offset[0] + Offset[1] * Offset[1]), 360.0f);
}

// The eye direction is a pure function of the two projected seats, so the same
// authoritative pair gives a consistent result on every client.
TEST(DouDizhuPresentation, LookDirectionMatchesProjectedGeometry)
{
	for(int From = 0; From < 3; From++)
	{
		for(int To = 0; To < 3; To++)
		{
			float FromX = 0.0f, FromY = 0.0f, ToX = 0.0f, ToY = 0.0f;
			CLayout::SeatOffset(From, &FromX, &FromY);
			CLayout::SeatOffset(To, &ToX, &ToY);

			float TargetX = 0.0f, TargetY = 0.0f;
			LookDirection(From, To, &TargetX, &TargetY);

			if(From == To)
			{
				// A seat looking at itself has no direction; the implementation
				// uses a stable downward fallback.
				EXPECT_GT(std::fabs(TargetX) + std::fabs(TargetY), 0.0f);
				continue;
			}

			const float ExpectedX = ToX - FromX;
			const float ExpectedY = ToY - FromY;
			const float ExpectedLength = std::sqrt(ExpectedX * ExpectedX + ExpectedY * ExpectedY);
			EXPECT_NEAR(TargetX, ExpectedX / ExpectedLength, 1e-4f);
			EXPECT_NEAR(TargetY, ExpectedY / ExpectedLength, 1e-4f);
		}
	}
}

// "A looks at B" must stay "A looks at B" from every client. The check is done
// on the projected coordinates, because that is what the other clients see.
TEST(DouDizhuPresentation, LookDirectionIsViewerIndependent)
{
	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		for(int Source = 0; Source < 3; Source++)
		{
			for(int Target = 0; Target < 3; Target++)
			{
				if(Source == Target)
					continue;

				const int RelativeSource = RelativeSeat(Source, Viewer, 3);
				const int RelativeTarget = RelativeSeat(Target, Viewer, 3);

				float TargetX = 0.0f, TargetY = 0.0f;
				LookDirection(RelativeSource, RelativeTarget, &TargetX, &TargetY);

				// The direction has to point from the projected source to the
				// projected target.
				float SourceX = 0.0f, SourceY = 0.0f, DestX = 0.0f, DestY = 0.0f;
				CLayout::SeatOffset(RelativeSource, &SourceX, &SourceY);
				CLayout::SeatOffset(RelativeTarget, &DestX, &DestY);
				const float DX = DestX - SourceX;
				const float DY = DestY - SourceY;
				const float Cross = TargetX * DY - TargetY * DX;
				EXPECT_NEAR(Cross, 0.0f, 1e-3f);
				EXPECT_GT(TargetX * DX + TargetY * DY, 0.0f);
			}
		}
	}
}

// Every viewer gets exactly one avatar per seat, its own avatar sits at the
// origin, and all client ids are unique and inside the legacy range.
TEST(DouDizhuPresentation, AvatarsAreCenteredAndIdsAreUnique)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		ASSERT_EQ(CountRole(Projection, EVisualRole::AVATAR), 3);
		EXPECT_FALSE(Projection.m_PublicOnly);
		EXPECT_EQ(Projection.m_ViewerSeat, Viewer);

		const CVisualTee *pOwn = FindAvatar(Projection, 0);
		ASSERT_NE(pOwn, nullptr);
		EXPECT_FLOAT_EQ(pOwn->m_X, 0.0f);
		EXPECT_FLOAT_EQ(pOwn->m_Y, 0.0f);
		EXPECT_EQ(pOwn->m_Seat, Viewer);

		std::set<int> Ids;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			EXPECT_GE(Tee.m_Id, 0);
			EXPECT_LT(Tee.m_Id, MAX_CLIENTS);
			EXPECT_TRUE(Ids.insert(Tee.m_Id).second) << "duplicate id " << Tee.m_Id;
		}
	}
}

// A hand that has not been revealed is private to its owner. Every other seat is
// reduced to backs, and a public only projection carries no face of a hand at
// all. The revealed case is covered by RevealedHandIsPublicToEveryViewer.
TEST(DouDizhuPresentation, UnrevealedHandsArePrivateToTheViewer)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::CARD_FACE)
				continue;
			EXPECT_EQ(Tee.m_Seat, Viewer);
			EXPECT_EQ(Tee.m_RelativeSeat, 0);
		}
		EXPECT_GT(CountRole(Projection, EVisualRole::CARD_BACK), 0);
	}

	CTestInput Test;
	const CProjection Public = BuildProjection(Session, -1, Test.m_Input);
	EXPECT_TRUE(Public.m_PublicOnly);
	EXPECT_EQ(CountRole(Public, EVisualRole::CARD_FACE), 0);
	EXPECT_EQ(Public.m_ViewerSeat, -1);
}

// A reveal makes the whole hand of the landlord public, so it is the one foreign
// hand every view reads as faces. A hand that was not revealed stays backs, and a
// seated landlord keeps its own visible card limit: the public hand of the others
// must not be used to bypass it.
TEST(DouDizhuPresentation, RevealedHandIsPublicToEveryViewer)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session, true));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	ASSERT_TRUE(Session.Seat(Landlord).m_Revealed);
	const int LandlordHand = static_cast<int>(Session.Seat(Landlord).m_Hand.size());
	ASSERT_GT(LandlordHand, 0);

	// A spectator reads the public hand of the landlord and nothing else. Every
	// real client keeps its id in the scoreboard, so the spectator maps only its
	// allowed slots and the tail of the last fan is the documented loss. Only a
	// card that actually got an id may be missing.
	{
		CTestInput Test;
		Test.m_Input.m_VisibleHandCards = 0;
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SPECTATOR, -1, 3, aAllowed);
		BuildVisualIdMapForSlots(aAllowed, nullptr, -1, Test.m_Input.m_aVisualId);
		const CProjection Projection = BuildProjection(Session, -1, Test.m_Input);
		int ExpectedFaces = 0;
		for(int Index = 0; Index < LandlordHand; Index++)
		{
			if(Test.m_Input.m_aVisualId[CVisualId::OpponentBack(Landlord, Index)] >= 0)
				ExpectedFaces++;
		}
		EXPECT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), ExpectedFaces);
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::CARD_FACE)
				continue;
			EXPECT_EQ(Tee.m_Seat, Landlord);
			EXPECT_GE(Tee.m_Id, 0);
			EXPECT_EQ(Tee.m_Slot, CVisualId::OpponentBack(Tee.m_RelativeSeat, Tee.m_CardIndex));
			char aSkin[MAX_SKIN_LENGTH] = "";
			FormatSkinName(Session.Seat(Landlord).m_Hand[Tee.m_CardIndex], aSkin, sizeof(aSkin));
			EXPECT_STREQ(Tee.m_aSkin, aSkin);
			float ExpectedX = 0.0f, ExpectedY = 0.0f;
			CLayout::OpponentBackOffset(Tee.m_RelativeSeat, Tee.m_CardIndex, LandlordHand, &ExpectedX, &ExpectedY);
			EXPECT_FLOAT_EQ(Tee.m_X, ExpectedX);
			EXPECT_FLOAT_EQ(Tee.m_Y, ExpectedY);
		}
	}

	// Every seated view: the landlord hand is public, both farmers stay hidden.
	//
	// Every real client keeps its id in the scoreboard, so a seated viewer maps
	// only the slots its own view projects and skips all occupied client ids.
	for(const int Viewer : {0, 1, 2})
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_VisibleHandCards = 6;
		Test.m_Input.m_ViewerClientId = Viewer;
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = aOccupied[1] = aOccupied[2] = true;
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SEATED, Viewer, 3, aAllowed);
		BuildVisualIdMapForSlots(aOccupied, aAllowed, Viewer, Test.m_Input.m_aVisualId, ViewProjectsPeople(EVisualView::SEATED));
		Test.m_Input.m_aAvatarId[0] = Viewer;
		for(int Relative = 1; Relative < 3; Relative++)
		{
			const int Seat = (Viewer + Relative) % 3;
			Test.m_Input.m_aAvatarId[Relative] = Test.m_Input.m_aVisualId[CVisualId::Avatar(Seat)];
		}
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);
		const int RelativeLandlord = RelativeSeat(Landlord, Viewer, 3);

		int OwnFaces = 0;
		int LandlordFaces = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::CARD_FACE)
				continue;
			if(Tee.m_RelativeSeat == 0)
			{
				EXPECT_EQ(Tee.m_Seat, Viewer) << "viewer " << Viewer;
				OwnFaces++;
				continue;
			}
			EXPECT_EQ(Tee.m_Seat, Landlord) << "viewer " << Viewer << " reads a hidden hand";
			EXPECT_EQ(Tee.m_RelativeSeat, RelativeLandlord) << "viewer " << Viewer;
			EXPECT_EQ(Tee.m_Slot, CVisualId::OpponentBack(Tee.m_RelativeSeat, Tee.m_CardIndex));
			LandlordFaces++;
		}
		// The own hand is capped by the configured limit, even when the landlord is
		// the viewer itself; the public hand never widens that cap.
		EXPECT_EQ(OwnFaces, std::min(6, static_cast<int>(Session.Seat(Viewer).m_Hand.size()))) << "viewer " << Viewer;
		if(Viewer == Landlord)
			EXPECT_EQ(LandlordFaces, 0) << "the landlord reads its own hand, not a second copy";
		else
			EXPECT_EQ(LandlordFaces, LandlordHand) << "viewer " << Viewer;

		// The farmers keep their backs, no back carries a face skin, and neither
		// fan loses a card of an unrevealed hand to a missing id.
		int aBacks[3] = {};
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::CARD_BACK)
				continue;
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_back") << "viewer " << Viewer;
			if(Tee.m_RelativeSeat > 0 && Tee.m_RelativeSeat < 3)
				aBacks[Tee.m_RelativeSeat]++;
		}
		for(const int Relative : {1, 2})
		{
			const int Seat = (Viewer + Relative) % 3;
			// The landlord reads as faces for every viewer that does not hold the
			// seat, so its fan carries no back at all in a farmer's view.
			const int ExpectedBacks = Seat == Landlord ? 0 :
				std::min(MAX_OPPONENT_BACKS, static_cast<int>(Session.Seat(Seat).m_Hand.size()));
			EXPECT_EQ(aBacks[Relative], ExpectedBacks) << "viewer " << Viewer << " fan " << Relative;
		}
	}
}

// The two opponent fans share the width above the table. A full hand of twenty
// backs must leave clear felt in the middle and stay clear of the watcher arc and
// of the AI switch, which is the one clickable object up there.
TEST(DouDizhuPresentation, OpponentFansStayApart)
{
	constexpr float TEE_HALF = 32.0f;
	ASSERT_EQ(CLayout::OPPONENT_CARDS_PER_ROW * 2, MAX_OPPONENT_BACKS);

	float LeftMax = -1000.0f, LeftMin = 1000.0f;
	float RightMin = 1000.0f, RightMax = -1000.0f;
	float TopMin = 1000.0f, BottomMax = -1000.0f;
	for(int Index = 0; Index < MAX_OPPONENT_BACKS; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::OpponentBackOffset(2, Index, MAX_OPPONENT_BACKS, &X, &Y);
		LeftMin = std::min(LeftMin, X - TEE_HALF);
		LeftMax = std::max(LeftMax, X + TEE_HALF);
		TopMin = std::min(TopMin, Y - TEE_HALF);
		BottomMax = std::max(BottomMax, Y + TEE_HALF);

		CLayout::OpponentBackOffset(1, Index, MAX_OPPONENT_BACKS, &X, &Y);
		RightMin = std::min(RightMin, X - TEE_HALF);
		RightMax = std::max(RightMax, X + TEE_HALF);
	}

	// Twenty cards reach 140 units from the seat centre, so two seats 360 apart
	// keep 80 units of felt between the fans instead of overlapping them.
	const float ExpectedHalfWidth = (CLayout::OPPONENT_CARDS_PER_ROW - 1) * CLayout::OPPONENT_STEP_X * 0.5f + TEE_HALF;
	EXPECT_FLOAT_EQ(CLayout::OPPONENT_GROUP_HALF_WIDTH, ExpectedHalfWidth);
	EXPECT_FLOAT_EQ(LeftMax, CLayout::OTHER_LEFT_X + CLayout::OPPONENT_GROUP_HALF_WIDTH);
	EXPECT_FLOAT_EQ(LeftMin, CLayout::OTHER_LEFT_X - CLayout::OPPONENT_GROUP_HALF_WIDTH);
	EXPECT_FLOAT_EQ(RightMin, CLayout::OTHER_RIGHT_X - CLayout::OPPONENT_GROUP_HALF_WIDTH);
	EXPECT_FLOAT_EQ(RightMax, CLayout::OTHER_RIGHT_X + CLayout::OPPONENT_GROUP_HALF_WIDTH);
	// Two seats 360 apart with a 140 unit fan each leave 80 units of felt in the
	// middle instead of overlapping the two groups.
	const float CentreGap = RightMin - LeftMax;
	EXPECT_FLOAT_EQ(CentreGap, CLayout::OTHER_RIGHT_X - CLayout::OTHER_LEFT_X - 2.0f * CLayout::OPPONENT_GROUP_HALF_WIDTH);
	EXPECT_GT(CentreGap, 79.0f) << "the two fans must not touch in the middle";

	// Both fans stay on the felt: its half width is 330, so even the outer card
	// body ends inside the cloth.
	EXPECT_LE(std::fabs(LeftMin), 330.0f);
	EXPECT_LE(RightMax, 330.0f);

	// The lowest drawn edge of the second row still clears the play row.
	EXPECT_GT(CLayout::TABLE_CENTER_Y - TEE_HALF, BottomMax);
	EXPECT_FLOAT_EQ(BottomMax, CLayout::OTHER_Y + CLayout::OPPONENT_GROUP_BOTTOM);
	EXPECT_FLOAT_EQ(TopMin, CLayout::OTHER_Y + CLayout::OPPONENT_FIRST_ROW_Y - TEE_HALF);
}

// The opponent fan must not reach the watcher arc, and the AI switch has to stay
// inside the default cursor distance after the seats moved out to 180.
TEST(DouDizhuPresentation, OpponentLayoutClearsWatchersAndKeepsTheSwitchReachable)
{
	constexpr float TEE_HALF = 32.0f;
	float aSeatX[3] = {};
	float aSeatY[3] = {};
	for(int Relative = 1; Relative <= 2; Relative++)
	{
		CLayout::SeatOffset(Relative, &aSeatX[Relative], &aSeatY[Relative]);
		float ToggleX = 0.0f, ToggleY = 0.0f;
		CLayout::SeatToggleOffset(Relative, &ToggleX, &ToggleY);
		EXPECT_LT(std::sqrt(ToggleX * ToggleX + ToggleY * ToggleY), 360.0f) << "seat switch " << Relative;

		// The switch sits above the fan, so its hit circle never covers a card.
		for(int Index = 0; Index < MAX_OPPONENT_BACKS; Index++)
		{
			float X = 0.0f, Y = 0.0f;
			CLayout::OpponentBackOffset(Relative, Index, MAX_OPPONENT_BACKS, &X, &Y);
			EXPECT_GT(CardSquareDistance(X, Y, ToggleX, ToggleY), CLayout::BUTTON_HIT_RADIUS) << "switch " << Relative << " card " << Index;
		}
	}

	// Every watcher body has to stay clear of both fans in x. Slot 0 is the
	// closest to the table, at |x| = 480 cos 4 degrees.
	for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::SpectatorOffset(Index, &X, &Y);
		for(const int Relative : {1, 2})
		{
			// A fan occupies y in [seat + 40 - 32, seat + 74 + 32], so a watcher
			// above or below that band cannot reach it whatever its x is.
			const float FanTop = aSeatY[Relative] + CLayout::OPPONENT_FIRST_ROW_Y - TEE_HALF;
			const float FanBottom = aSeatY[Relative] + CLayout::OPPONENT_GROUP_BOTTOM;
			if(Y + TEE_HALF <= FanTop || Y - TEE_HALF >= FanBottom)
				continue;
			const float FanEdge = aSeatX[Relative] + (Relative == 1 ? 1.0f : -1.0f) * CLayout::OPPONENT_GROUP_HALF_WIDTH;
			const float WatcherEdge = X + (X > 0.0f ? -TEE_HALF : TEE_HALF);
			EXPECT_GE(std::fabs(WatcherEdge - FanEdge), 20.0f) << "watcher " << Index << " reaches the fan of " << Relative;
		}
	}
}

// The prototype projects a prefix of the hand, and the visible count follows
// the actual hand size when the hand is smaller.
TEST(DouDizhuPresentation, VisibleHandCardsFollowsTheConfiguredLimit)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = 6;
	const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);
	const int HandSize = static_cast<int>(Session.Seat(0).m_Hand.size());
	ASSERT_GE(HandSize, 6);
	EXPECT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), 6);
	EXPECT_EQ(HandCardIndices(Projection), (std::vector<int>{0, 1, 2, 3, 4, 5}));

	// A hand that cannot fill the limit projects only what exists.
	Test.m_Input.m_VisibleHandCards = 100;
	const CProjection Full = BuildProjection(Session, 0, Test.m_Input);
	EXPECT_EQ(CountRole(Full, EVisualRole::CARD_FACE), HandSize);
}

// Hit testing must agree with the drawn position, including the lift applied to
// a selected card. A card is drawn as a 64 unit square, so the whole square is
// clickable: its top and bottom strips used to fall outside a 22 unit circle.
TEST(DouDizhuPresentation, HitTestingMatchesTheLayout)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int HandSize = static_cast<int>(Session.Seat(0).m_Hand.size());

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = 6;

	for(int Index = 0; Index < 6; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Index, false, &X, &Y);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), Index);
		// The top and bottom strips of the drawn card are part of the hit area.
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y - CLayout::HAND_HIT_HALF_HEIGHT), Index);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y + CLayout::HAND_HIT_HALF_HEIGHT), Index);
		// One unit past the top edge is outside every card of this hand.
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y - CLayout::HAND_HIT_HALF_HEIGHT - 1.0f), -1);
	}

	// The left column has no left neighbour, so its left edge and corners are
	// unambiguous; the right half of a card is shared with the next column by
	// design and is resolved by the nearest centre.
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(0, false, &X, &Y);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X - CLayout::HAND_HIT_HALF_WIDTH, Y), 0);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X - CLayout::HAND_HIT_HALF_WIDTH,
					 Y - CLayout::HAND_HIT_HALF_HEIGHT), 0);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X - CLayout::HAND_HIT_HALF_WIDTH,
					 Y + CLayout::HAND_HIT_HALF_HEIGHT), 0);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X - CLayout::HAND_HIT_HALF_WIDTH - 1.0f, Y), -1);
	}

	// A selected card is drawn higher; the hit area moves with it and still
	// covers its full height.
	Test.m_aSelected[2] = true;
	float X = 0.0f, Y = 0.0f;
	CLayout::HandCardOffset(2, true, &X, &Y);
	EXPECT_LT(Y, CLayout::HAND_Y);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), 2);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y - CLayout::HAND_HIT_HALF_HEIGHT), 2);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y + CLayout::HAND_HIT_HALF_HEIGHT), 2);

	// Buttons: only enabled slots are hittable, and the card change did not widen
	// the circular button region.
	for(int Button = 0; Button < 4; Button++)
		Test.m_Input.m_aButtons[Button] = false;
	Test.m_Input.m_aButtons[1] = true;

	float ButtonX = 0.0f, ButtonY = 0.0f;
	CLayout::ButtonOffset(1, &ButtonX, &ButtonY);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY), 1);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY + CLayout::BUTTON_HIT_RADIUS), 1);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY + CLayout::BUTTON_HIT_RADIUS + 1.0f), -1);

	float DisabledX = 0.0f, DisabledY = 0.0f;
	CLayout::ButtonOffset(0, &DisabledX, &DisabledY);
	EXPECT_EQ(HitTestButton(Test.m_Input, DisabledX, DisabledY), -1);
}

// The hit square must match the drawn square of every projected card, not just
// the layout constant: the projection is where the actual x and y come from.
TEST(DouDizhuPresentation, HandCardHitBoundsMatchTheProjection)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int HandSize = static_cast<int>(Session.Seat(0).m_Hand.size());

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = 1;
	const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);
	ASSERT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), 1);

	float X = 0.0f, Y = 0.0f;
	bool Found = false;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::CARD_FACE)
			continue;
		X = Tee.m_X;
		Y = Tee.m_Y;
		Found = true;
	}
	ASSERT_TRUE(Found);

	const float HX = CLayout::HAND_HIT_HALF_WIDTH;
	const float HY = CLayout::HAND_HIT_HALF_HEIGHT;
	// All four inside corners, the four edge midpoints and the centre.
	for(const std::pair<float, float> &Point : {std::pair<float, float>{X, Y},
										 std::pair<float, float>{X - HX + 0.5f, Y - HY + 0.5f},
										 std::pair<float, float>{X + HX - 0.5f, Y - HY + 0.5f},
										 std::pair<float, float>{X - HX + 0.5f, Y + HY - 0.5f},
										 std::pair<float, float>{X + HX - 0.5f, Y + HY - 0.5f},
										 std::pair<float, float>{X, Y - HY + 0.5f},
										 std::pair<float, float>{X, Y + HY - 0.5f},
										 std::pair<float, float>{X - HX + 0.5f, Y},
										 std::pair<float, float>{X + HX - 0.5f, Y}})
	{
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, Point.first, Point.second), 0)
			<< "point " << Point.first << "," << Point.second;
	}
	// One unit outside each side hits nothing when only this card is visible.
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X - HX - 1.0f, Y), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X + HX + 1.0f, Y), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y - HY - 1.0f), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y + HY + 1.0f), -1);

	// Cards above the visible limit are neither drawn nor clickable.
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), 0);
	Test.m_Input.m_VisibleHandCards = 0;
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), -1);

	// A missing selection array means nothing is lifted, which is the state a
	// fresh seat is in.
	Test.m_Input.m_VisibleHandCards = 1;
	Test.m_Input.m_pSelected = nullptr;
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), 0);
}

// Every card must have a usable skin name: the prefix marks it as a projected
// card and the protocol skin field is 24 bytes including the terminator.
TEST(DouDizhuPresentation, SkinNamesFitTheProtocolLimit)
{
	const CCardList &Deck = StandardDeck();
	ASSERT_EQ(static_cast<int>(Deck.size()), DECK_SIZE);
	std::set<std::string> Names;
	for(const CCard &Card : Deck)
	{
		char aSkin[MAX_SKIN_LENGTH] = "";
		FormatSkinName(Card, aSkin, sizeof(aSkin));
		const std::string Name(aSkin);
		EXPECT_EQ(Name.rfind("ddz1_", 0), 0u) << Name;
		EXPECT_LT(Name.size(), static_cast<size_t>(MAX_SKIN_LENGTH));
		EXPECT_TRUE(Names.insert(Name).second) << "duplicate skin " << Name;
	}
	EXPECT_EQ(Names.size(), static_cast<size_t>(DECK_SIZE));
}

// The card label travels in a 16 byte client name field, so every card needs a
// distinct label that fits.
TEST(DouDizhuPresentation, CardNamesFitTheProtocolLimit)
{
	std::set<std::string> Names;
	for(const CCard &Card : StandardDeck())
	{
		char aName[16] = "";
		FormatCard(Card, aName, sizeof(aName));
		const std::string Name(aName);
		EXPECT_LT(Name.size(), 16u) << Name;
		EXPECT_TRUE(Names.insert(Name).second) << "duplicate name " << Name;
	}
	EXPECT_EQ(Names.size(), static_cast<size_t>(DECK_SIZE));
}

// A projected played card is public information, so it stays visible to every
// viewer and keeps the seat of the player that played it.
TEST(DouDizhuPresentation, PlayedCardsArePublicAndKeepTheirOwner)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	// Lead one card so there is a public play to project.
	const int Leader = Session.ActingSeat();
	ASSERT_GE(Leader, 0);
	ASSERT_FALSE(Session.Seat(Leader).m_Hand.empty());
	CCardList Lead{Session.Seat(Leader).m_Hand.front()};
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Leader, Lead, aError, sizeof(aError))) << aError;

	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);
		EXPECT_EQ(CountRole(Projection, EVisualRole::PLAYED_CARD), 1);
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::PLAYED_CARD)
				continue;
			EXPECT_EQ(Tee.m_Seat, Leader);
			EXPECT_EQ(Tee.m_RelativeSeat, RelativeSeat(Leader, Viewer, 3));
		}
	}
}

// The stock snapshot only carries ids below LEGACY_MAX_CLIENTS, and the client
// interpolates a tee from the previous to the current snapshot by id. Two
// objects that share an id in one frame are therefore not just a rendering bug
// but a position jump on every client. The fixed segmentation has to keep every
// projection inside the id space and free of collisions, for spectators too.
TEST(DouDizhuPresentation, ProjectedIdsAreUniqueAndWithinLegacyRange)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	// Give the projection a public play and a full button row, so every segment
	// of the id range is occupied at the same time.
	const int Leader = Session.ActingSeat();
	ASSERT_GE(Leader, 0);
	ASSERT_FALSE(Session.Seat(Leader).m_Hand.empty());
	CCardList Lead{Session.Seat(Leader).m_Hand.front()};
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Leader, Lead, aError, sizeof(aError))) << aError;

	EXPECT_LE(CVisualId::COUNT, MAX_CLIENTS);

	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;
		for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
		{
			Test.m_Input.m_aButtons[Button] = true;
			Test.m_Input.m_apButtonNames[Button] = "Button";
		}

		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);
		std::set<int> Ids;
		std::set<int> ButtonIds;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			EXPECT_GE(Tee.m_Id, 0) << VisualRoleName(Tee.m_Role) << " viewer " << Viewer;
			EXPECT_LT(Tee.m_Id, MAX_CLIENTS) << VisualRoleName(Tee.m_Role) << " viewer " << Viewer;
			EXPECT_TRUE(Ids.insert(Tee.m_Id).second)
				<< "duplicate id " << Tee.m_Id << " on " << VisualRoleName(Tee.m_Role) << " viewer " << Viewer;
			// Slots are laid out in segments, so a button slot can never be handed to
			// another role. Avatars and opponent backs intentionally sit after the
			// buttons, so the check is a range test, not an upper bound.
			if(Tee.m_Role != EVisualRole::BUTTON)
				EXPECT_TRUE(Tee.m_Slot < CVisualId::Button(0) || Tee.m_Slot >= CVisualId::Button(0) + CVisualId::BUTTONS)
					<< "non button in the button slot segment";
			else
				ButtonIds.insert(Tee.m_Id);
		}

		// Every enabled button occupies its reserved slot, so hit testing by
		// slot index and snapping by id agree.
		ASSERT_EQ(CountRole(Projection, EVisualRole::BUTTON), CVisualId::BUTTONS);
		for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
			EXPECT_TRUE(ButtonIds.count(Test.m_Input.m_aVisualId[CVisualId::Button(Button)]) == 1)
				<< "button slot " << Button << " missing its own id";
	}
}

// A projected object has to keep its id when the hand sizes change: the client
// interpolates by id, so an id that migrates from a hand card to a card back or
// a button would animate a card across the table.
TEST(DouDizhuPresentation, ProjectedIdsAreStableWhenHandSizesChange)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	// The landlord leads, so projecting from its seat guarantees the played
	// card belongs to the viewer's own side of the table as well.
	const int Viewer = Session.ActingSeat();
	ASSERT_GE(Viewer, 0);

	CTestInput Before;
	Before.m_Input.m_VisibleHandCards = 6;
	const CProjection First = BuildProjection(Session, Viewer, Before.m_Input);

	// Shrink the visible hand and publish a play at the same time, which moves
	// the projection from an empty table to a populated one.
	ASSERT_FALSE(Session.Seat(Viewer).m_Hand.empty());
	CCardList Lead{Session.Seat(Viewer).m_Hand.front()};
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Viewer, Lead, aError, sizeof(aError))) << aError;

	CTestInput After;
	After.SyncWithSession(Session);
	After.m_Input.m_VisibleHandCards = 3;
	const CProjection Second = BuildProjection(Session, Viewer, After.m_Input);

	// Slot identity: role, side of the table, and index inside that side.
	const auto SlotKey = [](const CVisualTee &Tee) {
		return std::make_tuple(static_cast<int>(Tee.m_Role), Tee.m_RelativeSeat, Tee.m_CardIndex);
	};

	std::map<int, std::tuple<int, int, int>> BeforeSlots;
	for(const CVisualTee &Tee : First.m_Tees)
		BeforeSlots.emplace(Tee.m_Id, SlotKey(Tee));

	std::map<int, std::tuple<int, int, int>> AfterSlots;
	for(const CVisualTee &Tee : Second.m_Tees)
		AfterSlots.emplace(Tee.m_Id, SlotKey(Tee));

	int Shared = 0;
	for(const auto &Entry : BeforeSlots)
	{
		const auto Found = AfterSlots.find(Entry.first);
		if(Found == AfterSlots.end())
			continue;
		Shared++;
		EXPECT_EQ(Entry.second, Found->second)
			<< "id " << Entry.first << " changed slot between snapshots";
	}
	EXPECT_GT(Shared, 0);

	// Shrinking the visible hand must retire the surplus ids instead of reusing
	// them for the cards that are still shown: the retired cards keep a stable
	// prefix of the hand order.
	EXPECT_EQ(CountRole(Second, EVisualRole::CARD_FACE), 3);
	EXPECT_EQ(CountRole(First, EVisualRole::CARD_FACE), 6);
	EXPECT_EQ(CountRole(Second, EVisualRole::PLAYED_CARD), 1);
	std::set<int> FaceIds;
	for(const CVisualTee &Tee : Second.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::CARD_FACE)
			FaceIds.insert(Tee.m_Id);
	}
	EXPECT_EQ(FaceIds, (std::set<int>{After.m_Input.m_aVisualId[CVisualId::OwnCard(0)],
						  After.m_Input.m_aVisualId[CVisualId::OwnCard(1)],
						  After.m_Input.m_aVisualId[CVisualId::OwnCard(2)]}));
}

// Twenty cards no longer fit on one row inside the client aiming radius, so the
// layout uses two rows of ten. Two cards never share a centre. Whole 64 unit
// squares do overlap, so the hit test resolves a press by nearest centre; the row
// step still has to keep the two rows distinguishable.
TEST(DouDizhuPresentation, HandLayoutHasTwoRows)
{
	ASSERT_EQ(CLayout::HAND_CARDS_PER_ROW * 2, MAX_HAND_CARDS);

	std::set<std::pair<int, int>> Seen;
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Index, false, &X, &Y);
		const std::pair<int, int> Key(static_cast<int>(X), static_cast<int>(Y));
		EXPECT_TRUE(Seen.insert(Key).second) << "index " << Index << " repeats a position";
		EXPECT_LE(std::sqrt(X * X + Y * Y), 360.0f) << "index " << Index << " is outside the aiming radius";
	}
	EXPECT_EQ(Seen.size(), static_cast<size_t>(MAX_HAND_CARDS));

	// Row 0 holds the first ten, row 1 the next ten.
	for(int Column = 0; Column < CLayout::HAND_CARDS_PER_ROW; Column++)
	{
		float X0 = 0.0f, Y0 = 0.0f, X1 = 0.0f, Y1 = 0.0f;
		CLayout::HandCardOffset(Column, false, &X0, &Y0);
		CLayout::HandCardOffset(Column + CLayout::HAND_CARDS_PER_ROW, false, &X1, &Y1);
		EXPECT_FLOAT_EQ(X1, X0) << "rows are not aligned at column " << Column;
		EXPECT_FLOAT_EQ(Y1 - Y0, CLayout::HAND_ROW_STEP_Y);
	}

	// Within a row the step is constant, and the row is centred on the origin.
	for(int Column = 1; Column < CLayout::HAND_CARDS_PER_ROW; Column++)
	{
		float PrevX = 0.0f, PrevY = 0.0f, X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Column - 1, false, &PrevX, &PrevY);
		CLayout::HandCardOffset(Column, false, &X, &Y);
		EXPECT_FLOAT_EQ(X - PrevX, CLayout::HAND_STEP_X);
		EXPECT_FLOAT_EQ(Y, PrevY);
	}
	float FirstX = 0.0f, FirstY = 0.0f, LastX = 0.0f, LastY = 0.0f;
	CLayout::HandCardOffset(0, false, &FirstX, &FirstY);
	CLayout::HandCardOffset(CLayout::HAND_CARDS_PER_ROW - 1, false, &LastX, &LastY);
	EXPECT_NEAR(FirstX + LastX, 0.0f, 1e-3f) << "the first row is not centred";

	// The two rows must not share a hit centre line: the row step is larger than a
	// single card's height, so a press between the rows is nearer to one of them
	// and never ambiguous.
	EXPECT_GT(CLayout::HAND_ROW_STEP_Y, CLayout::HAND_HIT_HALF_HEIGHT);
	// Neighbouring columns overlap once the whole square is clickable, which is
	// why the hit test picks the nearest card instead of the first one.
	EXPECT_LT(CLayout::HAND_STEP_X, 2.0f * CLayout::HAND_HIT_HALF_WIDTH);
}

// The landlord holds twenty cards and every one of them has to be projected: a
// card that is not projected can neither be seen nor clicked.
TEST(DouDizhuPresentation, AllTwentyCardsAreProjected)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	ASSERT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)MAX_HAND_CARDS);

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;
	const CProjection Projection = BuildProjection(Session, Landlord, Test.m_Input);

	ASSERT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), MAX_HAND_CARDS);

	std::vector<int> Expected;
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
		Expected.push_back(Index);
	EXPECT_EQ(HandCardIndices(Projection), Expected);

	// Every projected card carries the skin of the card in the hand. The label is
	// empty now: a name plate would cover the card face, so the skin is the only
	// thing that identifies the card on screen.
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::CARD_FACE)
			continue;
		char aSkin[MAX_SKIN_LENGTH] = "";
		FormatSkinName(Session.Seat(Landlord).m_Hand[Tee.m_CardIndex], aSkin, sizeof(aSkin));
		EXPECT_STREQ(Tee.m_aSkin, aSkin);
		EXPECT_EQ(Tee.m_aName[0], '\0') << "card face carries a name: '" << Tee.m_aName << "'";
	}
}

// The last card of a full hand has to be reachable, otherwise the second row is
// drawn but unplayable.
TEST(DouDizhuPresentation, HitTestReachesLastCard)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	const int HandSize = static_cast<int>(Session.Seat(Landlord).m_Hand.size());
	ASSERT_EQ(HandSize, MAX_HAND_CARDS);

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;

	for(int Index = 0; Index < HandSize; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Index, false, &X, &Y);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), Index);
	}

	// The top and bottom strips of the last card are part of the hit area too,
	// and one unit past its lower edge hits nothing.
	float LastX = 0.0f, LastY = 0.0f;
	CLayout::HandCardOffset(HandSize - 1, false, &LastX, &LastY);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LastX, LastY - CLayout::HAND_HIT_HALF_HEIGHT), HandSize - 1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LastX, LastY + CLayout::HAND_HIT_HALF_HEIGHT), HandSize - 1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LastX, LastY + CLayout::HAND_HIT_HALF_HEIGHT + 1.0f), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LastX + CLayout::HAND_HIT_HALF_WIDTH + 1.0f, LastY), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, 0.0f, 0.0f), -1);

	// A selected last card moves with its lift and keeps its full height.
	Test.m_aSelected[HandSize - 1] = true;
	float LiftedX = 0.0f, LiftedY = 0.0f;
	CLayout::HandCardOffset(HandSize - 1, true, &LiftedX, &LiftedY);
	EXPECT_FLOAT_EQ(LiftedY, LastY - CLayout::HAND_SELECTED_LIFT);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LiftedX, LiftedY), HandSize - 1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LiftedX, LiftedY - CLayout::HAND_HIT_HALF_HEIGHT), HandSize - 1);
}

// Neighbouring hit squares overlap: a card is 64 wide while the column step is
// 36, and 64 tall while the row step is 56. The client draws the projected tee of
// a higher client id later, and BuildVisualIdMap hands out ascending ids in slot
// order, so the card of the higher index is the one visible on top. The hit test
// has to agree with that layer: in an overlap the top card wins, not the nearer
// centre, which would select a card hidden under its neighbour.
TEST(DouDizhuPresentation, HitTestPicksTopmostCard)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	const int HandSize = static_cast<int>(Session.Seat(Landlord).m_Hand.size());
	ASSERT_GE(HandSize, 4);

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;

	// A point between card 2 and card 3 that lies inside both squares belongs to
	// card 3, which is drawn on top; this holds on both sides of the midpoint.
	float LeftX = 0.0f, LeftY = 0.0f, RightX = 0.0f, RightY = 0.0f;
	CLayout::HandCardOffset(2, false, &LeftX, &LeftY);
	CLayout::HandCardOffset(3, false, &RightX, &RightY);
	ASSERT_FLOAT_EQ(LeftY, RightY);

	const float Step = RightX - LeftX;
	ASSERT_LT(Step, 2.0f * CLayout::HAND_HIT_HALF_WIDTH) << "the test needs overlapping squares";
	ASSERT_GT(Step, 0.0f);

	const float LowerProbe = LeftX + Step * 0.4f;
	const float UpperProbe = LeftX + Step * 0.6f;
	ASSERT_LT(std::fabs(LowerProbe - LeftX), CLayout::HAND_HIT_HALF_WIDTH) << "probe is not inside the left card";
	ASSERT_LT(std::fabs(LowerProbe - RightX), CLayout::HAND_HIT_HALF_WIDTH) << "probe is not inside the right card";
	ASSERT_LT(std::fabs(UpperProbe - LeftX), CLayout::HAND_HIT_HALF_WIDTH);
	ASSERT_LT(std::fabs(UpperProbe - RightX), CLayout::HAND_HIT_HALF_WIDTH);

	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LowerProbe, LeftY), 3) << "the drawn right card wins the overlap";
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperProbe, LeftY), 3);

	// The left card still owns the part of its square that no later card covers.
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LeftX - Step * 0.25f, LeftY), 2);

	// The same holds vertically between the two rows: the second row is drawn on
	// top, so the whole shared strip belongs to it. The strip is the last 8 units
	// of the upper card, from LowerY - 32 to UpperY + 32.
	float UpperX = 0.0f, UpperY = 0.0f, LowerX = 0.0f, LowerY = 0.0f;
	CLayout::HandCardOffset(0, false, &UpperX, &UpperY);
	CLayout::HandCardOffset(CLayout::HAND_CARDS_PER_ROW, false, &LowerX, &LowerY);
	EXPECT_FLOAT_EQ(UpperX, LowerX);
	const float RowStep = LowerY - UpperY;
	ASSERT_LT(RowStep, 2.0f * CLayout::HAND_HIT_HALF_HEIGHT) << "the test needs overlapping rows";
	const float UpperCardEdge = UpperY + CLayout::HAND_HIT_HALF_HEIGHT;
	const float LowerCardEdge = LowerY - CLayout::HAND_HIT_HALF_HEIGHT;
	ASSERT_LT(LowerCardEdge, UpperCardEdge) << "the two rows do not share a strip";
	ASSERT_GT(LowerCardEdge, UpperY) << "the shared strip is above the upper card centre";
	ASSERT_LT(UpperCardEdge, LowerY) << "the shared strip is below the lower card centre";
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperX, UpperY), 0);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LowerX, LowerY), CLayout::HAND_CARDS_PER_ROW);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperX, LowerCardEdge + 2.0f), CLayout::HAND_CARDS_PER_ROW);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperX, UpperCardEdge - 2.0f), CLayout::HAND_CARDS_PER_ROW);
	// Above the shared strip the upper card is the only one under the target.
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperX, LowerCardEdge - 2.0f), 0);
}


// Buttons and cards are two independent hit regions. A press aimed at a button must
// never select a card, and a click aimed at a card must never press a button,
// including the lifted position of a selected card.
TEST(DouDizhuPresentation, HandAndButtonHitRegionsDoNotOverlap)
{
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
	{
		float ButtonX = 0.0f, ButtonY = 0.0f;
		CLayout::ButtonOffset(Button, &ButtonX, &ButtonY);
		for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
		{
			for(const bool Selected : {false, true})
			{
				float CardX = 0.0f, CardY = 0.0f;
				CLayout::HandCardOffset(Index, Selected, &CardX, &CardY);
				// The card region is a square and the button region a circle, so the
				// gap is the distance from the button centre to the nearest point of
				// the square.
				EXPECT_GT(CardSquareDistance(CardX, CardY, ButtonX, ButtonY), CLayout::BUTTON_HIT_RADIUS)
					<< "button " << Button << " overlaps card " << Index
					<< (Selected ? " (selected)" : " (resting)");
			}
		}
	}

	// The end to end consequence: with a button enabled, a press on its centre
	// hits the button and reports no card, and a press on a card centre hits the
	// card and reports no button.
	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;
	Test.m_Input.m_aButtons[1] = true;
	Test.m_Input.m_apButtonNames[1] = "Ready";

	float ButtonX = 0.0f, ButtonY = 0.0f;
	CLayout::ButtonOffset(1, &ButtonX, &ButtonY);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY), 1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, MAX_HAND_CARDS, ButtonX, ButtonY), -1);

	float CardX = 0.0f, CardY = 0.0f;
	CLayout::HandCardOffset(0, false, &CardX, &CardY);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, MAX_HAND_CARDS, CardX, CardY), 0);
	EXPECT_EQ(HitTestButton(Test.m_Input, CardX, CardY), -1);

	// The top edge of a selected card is the nearest point of any card to a
	// button, and it is still below the round button region.
	float LiftX = 0.0f, LiftY = 0.0f;
	CLayout::HandCardOffset(0, true, &LiftX, &LiftY);
	EXPECT_GT(CardSquareDistance(LiftX, LiftY, ButtonX, ButtonY), CLayout::BUTTON_HIT_RADIUS);
}

// A seat driven by the server is projected like any other seat. Its label no
// longer carries a marker, because every display name is hidden to keep the name
// plate off the cards; what remains testable is that the seat still gets its own
// avatar slot and an empty name.
TEST(DouDizhuPresentation, BotSeatIsProjectedAsAvatar)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	// Seat 1 does not act in this hand, so its projection is stable.
	bool aBots[MAX_SEATS] = {false, false, false, false};
	aBots[1] = true;

	CTestInput Test;
	Test.m_Input.m_pSeatIsBot = aBots;
	const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);

	const CVisualTee *pBot = FindAvatar(Projection, 1);
	ASSERT_NE(pBot, nullptr);
	EXPECT_EQ(pBot->m_Seat, 1);
	EXPECT_EQ(pBot->m_Slot, CVisualId::Avatar(1));
	EXPECT_EQ(pBot->m_aName[0], '\0') << "a server driven seat must not draw a name plate either";

	const CVisualTee *pHuman = FindAvatar(Projection, 0);
	ASSERT_NE(pHuman, nullptr);
	EXPECT_EQ(pHuman->m_Seat, 0);
	EXPECT_EQ(pHuman->m_aName[0], '\0');

	// The two seats stay distinguishable through the projection even though the
	// label is empty: each seat owns a separate avatar slot.
	EXPECT_NE(pBot->m_Slot, pHuman->m_Slot);

	// Clearing the flag changes nothing visible, which proves the marker no
	// longer comes from the projection at all.
	CTestInput Unflagged;
	const CProjection Plain = BuildProjection(Session, 0, Unflagged.m_Input);
	for(const CVisualTee &Tee : Plain.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::AVATAR)
			continue;
		EXPECT_EQ(Tee.m_aName[0], '\0') << "avatar carries a name: '" << Tee.m_aName << "'";
	}
}

// The slot map must never hand a projected object the id of a client that is
// actually in the game, and never the id of the viewer itself. Every real client
// keeps its stock player object for the scoreboard, so all of its ids are reserved.
TEST(DouDizhuPresentation, VisualIdMapSkipsOccupiedAndViewer)
{
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[3] = true;

	int aMap[CVisualId::COUNT] = {};
	BuildVisualIdMap(aOccupied, 3, aMap);

	std::set<int> Seen;
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
	{
		const int Id = aMap[Slot];
		ASSERT_GE(Id, 0) << "slot " << Slot << " has no id although ids are available";
		EXPECT_LT(Id, MAX_CLIENTS);
		EXPECT_NE(Id, 3) << "viewer id handed to a projected object";
		EXPECT_FALSE(aOccupied[Id]) << "occupied id " << Id << " handed to slot " << Slot;
		EXPECT_TRUE(Seen.insert(Id).second) << "duplicate id " << Id;
	}
	EXPECT_EQ(static_cast<int>(Seen.size()), CVisualId::COUNT);
}

// On a crowded server the free ids run out. The map drops the tail of the slot
// order and keeps the head, so the watcher row survives and the opponent card
// backs are what disappears. Both matter: a watcher row that loses entries on a
// busy table is a visible bug, while a missing card back is only a smaller fan.
TEST(DouDizhuPresentation, VisualIdMapKeepsTheWatcherRowWhenIdsRunOut)
{
	// Two real seats plus the viewer, i.e. the crowded case: fewer free ids than
	// slots. The map drops the tail, which is the opponent card backs, so the
	// watcher row at the head of the spectator view still gets its ids.
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[0] = true;
	aOccupied[1] = true;
	aOccupied[5] = true;
	aOccupied[6] = true;
	aOccupied[7] = true;
	aOccupied[8] = true;

	int aMap[CVisualId::COUNT] = {};
	BuildVisualIdMap(aOccupied, 5, aMap);

	std::set<int> Seen;
	int Assigned = 0;
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
	{
		const int Id = aMap[Slot];
		if(Id < 0)
			break;
		Assigned++;
		EXPECT_NE(Id, 5) << "viewer id handed to a projected object";
		EXPECT_FALSE(aOccupied[Id]) << "occupied id " << Id << " handed to slot " << Slot;
		EXPECT_TRUE(Seen.insert(Id).second) << "duplicate id " << Id;
	}
	// 128 ids minus the six reserved ones.
	EXPECT_EQ(Assigned, MAX_CLIENTS - 6);
	// The whole watcher row survives, and so does every interactive object.
	for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
		EXPECT_GE(aMap[CVisualId::Spectator(Index)], 0) << "watcher slot " << Index << " lost its id";
	EXPECT_GE(aMap[CVisualId::Hint()], 0);
	EXPECT_GE(aMap[CVisualId::TableLeave()], 0);
	EXPECT_GE(aMap[CVisualId::Avatar(2)], 0);
	EXPECT_GE(aMap[CVisualId::ChatHead(CVisualId::CHAT_HEADS - 1)], 0);
	// The tail that is dropped is the far end of the opponent card backs, which is
	// the only thing the layout can do without. The first backs still get an id,
	// because the segment is a contiguous range and only its end runs out.
	EXPECT_GE(aMap[CVisualId::OpponentBack(0, 0)], 0);
	EXPECT_LT(aMap[CVisualId::OpponentBack(CVisualId::OPPONENT_BACK_SLOTS - 1, MAX_OPPONENT_BACKS - 1)], 0);
}

// A nearly full server cannot give every slot an id. The map has to fail in a
// defined way: the tail is left unassigned and the head stays unique, so the
// interactive objects survive and only the opponent card backs disappear.
TEST(DouDizhuPresentation, VisualIdMapRunsOutGracefully)
{
	bool aOccupied[MAX_CLIENTS] = {};
	const int Available = 40;
	for(int Id = 0; Id < MAX_CLIENTS - Available; Id++)
		aOccupied[Id] = true;

	int aMap[CVisualId::COUNT] = {};
	BuildVisualIdMap(aOccupied, -1, aMap);

	int Assigned = 0;
	std::set<int> Seen;
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
	{
		if(aMap[Slot] < 0)
		{
			// Nothing may be assigned after the first gap, otherwise an important
			// slot could be dropped while a card back still got an id.
			for(int Rest = Slot; Rest < CVisualId::COUNT; Rest++)
				EXPECT_LT(aMap[Rest], 0) << "slot " << Rest << " assigned after a gap";
			break;
		}
		Assigned++;
		EXPECT_TRUE(Seen.insert(aMap[Slot]).second) << "duplicate id " << aMap[Slot];
	}
	EXPECT_EQ(Assigned, Available);

	// The slots that survive are the interactive ones: hand, table, buttons and
	// the hint all come before the opponent card backs.
	EXPECT_GE(Assigned, CVisualId::OwnCard(0) + CVisualId::OWN_CARDS);
}

// The commit hint is the only object with a readable name, and it only exists
// while the viewer is the seat that has to act. A hint on someone else's turn
// would tell a waiting player to press a key that does nothing.
TEST(DouDizhuPresentation, HintAppearsOnlyForActingViewer)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	CTestInput Acting;
	Acting.SyncWithSession(Session);
	Acting.m_Input.m_ViewerActs = true;
	const CProjection WithHint = BuildProjection(Session, 0, Acting.m_Input);
	ASSERT_EQ(CountRole(WithHint, EVisualRole::HINT), 1);
	for(const CVisualTee &Tee : WithHint.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::HINT)
			continue;
		EXPECT_STREQ(Tee.m_aName, "SPACE / CLICK");
		EXPECT_EQ(Tee.m_Slot, CVisualId::Hint());
		EXPECT_LT(std::string(Tee.m_aName).size(), sizeof(Tee.m_aName));
		// The hint is a plain tee, not a card: no skin that could be mistaken for
		// a face, and no freeze bar of its own.
		EXPECT_STREQ(Tee.m_aSkin, "default");
		EXPECT_EQ(Tee.m_FreezeStart, 0);
		EXPECT_EQ(Tee.m_FreezeEnd, 0);
	}

	CTestInput Waiting;
	Waiting.SyncWithSession(Session);
	Waiting.m_Input.m_ViewerActs = false;
	const CProjection NoHint = BuildProjection(Session, 0, Waiting.m_Input);
	EXPECT_EQ(CountRole(NoHint, EVisualRole::HINT), 0);

	// A spectator has no turn at all, so the same flag must not produce a hint.
	CTestInput Spectator;
	Spectator.SyncWithSession(Session);
	Spectator.m_Input.m_ViewerActs = true;
	const CProjection Public = BuildProjection(Session, -1, Spectator.m_Input);
	EXPECT_EQ(CountRole(Public, EVisualRole::HINT), 0);
}

// Dealing is public. Until the last card has arrived the projection may only
// carry card backs, because a face or a skin name would tell the viewer which
// cards it holds before the animation is over, and would tell it the hand of a
// seat it is not playing.
TEST(DouDizhuPresentation, DealingProjectionHidesCardFaces)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 100 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << aError;
	}
	// One tick enters DEALING; the fast config deals for two ticks.
	Session.Tick();
	ASSERT_EQ(Session.State(), ESessionState::DEALING);

	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		EXPECT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), 0)
			<< "card face projected during dealing, viewer " << Viewer;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::CARD_BACK)
				continue;
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_back");
			EXPECT_EQ(Tee.m_aName[0], '\0');
		}
	}
}

// A played card travels from the seat that played it to the table. The client
// interpolates between two snapshots that share an id, so the first frame has to
// sit on the owner and the last frame on the table slot.
TEST(DouDizhuPresentation, PlayedCardAnimatesFromSeatToTable)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	const int Leader = Session.ActingSeat();
	ASSERT_GE(Leader, 0);
	ASSERT_FALSE(Session.Seat(Leader).m_Hand.empty());
	CCardList Lead{Session.Seat(Leader).m_Hand.front()};
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Leader, Lead, aError, sizeof(aError))) << aError;

	const int Viewer = Leader;
	const int RelativeOwner = RelativeSeat(Leader, Viewer, 3);

	CTestInput Test;
	Test.SyncWithSession(Session);
	ASSERT_GE(Test.m_Input.m_LastPlayTick, 0);

	float SeatX = 0.0f, SeatY = 0.0f;
	CLayout::SeatOffset(RelativeOwner, &SeatX, &SeatY);
	float TableX = 0.0f, TableY = 0.0f;
	CLayout::TableCardOffset(0, 1, &TableX, &TableY);

	const auto PlayedPosition = [&](int SessionTick, float *pX, float *pY) {
		CTestInput Probe;
		Probe.SyncWithSession(Session);
		Probe.m_Input.m_SessionTick = SessionTick;
		const CProjection Projection = BuildProjection(Session, Viewer, Probe.m_Input);
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::PLAYED_CARD || Tee.m_CardIndex != 0)
				continue;
			*pX = Tee.m_X;
			*pY = Tee.m_Y;
			return true;
		}
		return false;
	};

	float X = 0.0f, Y = 0.0f;
	ASSERT_TRUE(PlayedPosition(Test.m_Input.m_LastPlayTick, &X, &Y));
	EXPECT_NEAR(X, SeatX, 1.0f) << "the play does not start at the seat";
	EXPECT_NEAR(Y, SeatY, 1.0f);

	ASSERT_TRUE(PlayedPosition(Test.m_Input.m_LastPlayTick + 12, &X, &Y));
	EXPECT_NEAR(X, TableX, 1.0f) << "the play does not reach the table";
	EXPECT_NEAR(Y, TableY, 1.0f);

	// The movement is monotone in between: a card that overshoots and comes back
	// would read as a bounce on the client.
	float PrevX = SeatX, PrevY = SeatY;
	for(int Step = 1; Step <= 12; Step++)
	{
		ASSERT_TRUE(PlayedPosition(Test.m_Input.m_LastPlayTick + Step, &X, &Y));
		const float PrevDistance = std::fabs(TableX - PrevX) + std::fabs(TableY - PrevY);
		const float Distance = std::fabs(TableX - X) + std::fabs(TableY - Y);
		EXPECT_LE(Distance, PrevDistance + 0.01f) << "step " << Step << " moves away from the table";
		PrevX = X;
		PrevY = Y;
	}
}

// A person keeps its display name: the table avatar, the lobby avatar and the
// chat stand-in all represent somebody. Only objects keep an empty name, because
// a name plate would be drawn over a card face or a button label.
TEST(DouDizhuPresentation, OnlyPeopleCarryNames)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	CVisualIdentity aIdentity[MAX_SEATS];
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		aIdentity[Seat].m_Valid = true;
		str_format(aIdentity[Seat].m_aName, sizeof(aIdentity[Seat].m_aName), "player-%d", Seat);
		str_copy(aIdentity[Seat].m_aSkin, "default", sizeof(aIdentity[Seat].m_aSkin));
	}

	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_pSeatIdentity = aIdentity;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);
		ASSERT_GT(CountRole(Projection, EVisualRole::AVATAR), 0);
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(RoleShowsName(Tee.m_Role) && Tee.m_Role != EVisualRole::HINT)
			{
				EXPECT_GT(Tee.m_aName[0], '\0') << "viewer " << Viewer << " seat " << Tee.m_Seat;
				continue;
			}
			if(Tee.m_Role == EVisualRole::HINT)
				continue;
			EXPECT_EQ(Tee.m_aName[0], '\0') << "role " << VisualRoleName(Tee.m_Role);
		}
	}

	// The lobby thumbnail is the same kind of object: its seats keep the real
	// identity and its switches stay unnamed.
	CTestInput Lobby;
	Lobby.m_Input.m_SeatCount = Session.SeatCount();
	Lobby.m_Input.m_pSeatIdentity = aIdentity;
	Lobby.m_Input.m_SeatTogglesEnabled = true;
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		Lobby.m_Input.m_aSeatToggleVisible[Seat] = true;
	Lobby.m_Input.m_aButtons[1] = true;
	Lobby.m_Input.m_apButtonNames[1] = "Join";
	const CProjection LobbyProjection = BuildLobbyProjection(Lobby.m_Input);
	ASSERT_EQ(CountRole(LobbyProjection, EVisualRole::LOBBY_AVATAR), Session.SeatCount());
	for(const CVisualTee &Tee : LobbyProjection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::LOBBY_AVATAR)
			EXPECT_GT(Tee.m_aName[0], '\0') << "seat " << Tee.m_Seat;
		else
			EXPECT_EQ(Tee.m_aName[0], '\0') << "role " << VisualRoleName(Tee.m_Role);
	}
}

// The countdown window has to keep its length while the remaining time shrinks.
// A window whose start moves with the clock would keep the bar near full, which
// is exactly the bug the derived window is meant to avoid.
TEST(DouDizhuPresentation, FreezeWindowKeepsItsLength)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	// The session exposes the phase window; the controller converts it to server
	// ticks. This checks the property the conversion relies on.
	const int Duration = Session.StateDurationTicks();
	ASSERT_GT(Duration, 0);
	const int Remaining = Session.DeadlineTicks();
	ASSERT_GT(Remaining, 0);
	EXPECT_LE(Remaining, Duration) << "the deadline is further away than the phase window";

	const int ServerTick = 1000;
	const int End = ServerTick + Remaining;
	const int StartA = End - Duration;
	Session.Tick();
	const int EndLater = ServerTick + Session.DeadlineTicks();
	const int StartLater = EndLater - Session.StateDurationTicks();
	EXPECT_EQ(Session.StateDurationTicks(), Duration) << "the phase length changed while ticking";
	EXPECT_EQ(StartLater - StartA, EndLater - End) << "the window moved unevenly";
}

// Every play has to land on the same centred row, whatever seat played it and
// however many cards there are. A play that keeps the offset of its owner would
// put the trick beside the seat instead of on the table.
TEST(DouDizhuPresentation, EveryPlayIsCentredOnTheTable)
{
	for(int Count = 1; Count <= MAX_HAND_CARDS; Count++)
	{
		float FirstX = 0.0f, FirstY = 0.0f, LastX = 0.0f, LastY = 0.0f;
		CLayout::TableCardOffset(0, Count, &FirstX, &FirstY);
		CLayout::TableCardOffset(Count - 1, Count, &LastX, &LastY);
		EXPECT_NEAR(FirstX + LastX, 0.0f, 1e-3f) << "play of " << Count << " is not centred";
		EXPECT_FLOAT_EQ(FirstY, CLayout::TABLE_CENTER_Y);
		EXPECT_FLOAT_EQ(LastY, CLayout::TABLE_CENTER_Y);
		// The row stays readable instead of collapsing onto one point.
		if(Count > 1)
			EXPECT_FLOAT_EQ(LastX - FirstX, CLayout::TABLE_CARD_STEP_X * static_cast<float>(Count - 1));
	}
}

// The projection has to place every played card on the shared row, seen from any
// angle: the table belongs to nobody, so the owner only matters as the start of
// the animation and never as the resting place.
TEST(DouDizhuPresentation, ProjectedPlayRestsOnTheCentreRow)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	const int Leader = Session.ActingSeat();
	ASSERT_GE(Leader, 0);
	ASSERT_FALSE(Session.Seat(Leader).m_Hand.empty());
	// A single is always a legal lead, so the test does not depend on the shape
	// of the dealt hand.
	CCardList Lead{Session.Seat(Leader).m_Hand.front()};
	char aError[128] = "";
	ASSERT_TRUE(Session.Play(Leader, Lead, aError, sizeof(aError))) << aError;

	const int Played = static_cast<int>(Lead.size());
	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		// Skip the slide: after the animation the card has to be on the table.
		Test.m_Input.m_SessionTick = Test.m_Input.m_LastPlayTick + 12;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		float MinX = 1e9f, MaxX = -1e9f;
		int Seen = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::PLAYED_CARD)
				continue;
			Seen++;
			EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::TABLE_CENTER_Y) << "viewer " << Viewer;
			MinX = std::min(MinX, Tee.m_X);
			MaxX = std::max(MaxX, Tee.m_X);
		}
		EXPECT_EQ(Seen, Played) << "viewer " << Viewer;
		if(Seen > 0)
			EXPECT_NEAR(MinX + MaxX, 0.0f, 1.0f) << "viewer " << Viewer << " sees an off centre play";
	}
}

// The lobby offers a switch above every seat no client holds. It is a button that
// belongs to a seat, unlike the viewer's own phase buttons, and the skin states
// what the seat currently is, so a click has a visible effect on the next frame.
TEST(DouDizhuPresentation, LobbyOffersSeatSwitches)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	ASSERT_TRUE(Session.SetSeatClient(0, 100));
	Session.SetConnected(0, true);
	// Seats 1 and 2 stay empty, which is what the switch is for. A seat the
	// server already drives reports the AI state instead.
	Session.SetBot(1, true);
	ASSERT_EQ(Session.State(), ESessionState::LOBBY);

	CTestInput Test;
	Test.m_Input.m_SeatTogglesEnabled = true;
	Test.m_Input.m_aSeatToggleVisible[1] = true;
	Test.m_Input.m_aSeatToggleVisible[2] = true;
	Test.m_Input.m_aSeatBotChoices[1] = true;
	Test.m_Input.m_aSeatBotChoices[2] = false;

	// A real client id per seat, as the controller would assign them.
	const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);
	ASSERT_EQ(CountSeatToggles(Projection), 2);

	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::BUTTON || Tee.m_Seat < 0)
			continue;
		EXPECT_EQ(Tee.m_aName[0], '\0') << "a switch must not draw a name plate";
		EXPECT_GE(Tee.m_RelativeSeat, 1);
		EXPECT_LE(Tee.m_RelativeSeat, 2);
		EXPECT_EQ(Tee.m_Slot, CVisualId::SeatToggle(Tee.m_RelativeSeat));
		if(Tee.m_Seat == 1)
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_button_ai");
		else
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_button_human");
	}

	// A spectator has no seat, so no switch is offered.
	CTestInput Spectator;
	Spectator.m_Input.m_SeatTogglesEnabled = true;
	Spectator.m_Input.m_aSeatToggleVisible[1] = true;
	Spectator.m_Input.m_aSeatToggleVisible[2] = true;
	EXPECT_EQ(CountSeatToggles(BuildProjection(Session, -1, Spectator.m_Input)), 0);

	// Outside the lobby the switches are gone: changing who holds a seat mid hand
	// would move cards between players.
	CTestInput Disabled = Test;
	Disabled.m_Input.m_SeatTogglesEnabled = false;
	EXPECT_EQ(CountSeatToggles(BuildProjection(Session, 0, Disabled.m_Input)), 0);
}

// The switch is hit tested like a button of its own seat, and it never shadows a
// card: its centre is far from the hand and from the viewer's button row.
TEST(DouDizhuPresentation, SeatSwitchHitTest)
{
	CTestInput Test;
	Test.m_Input.m_SeatTogglesEnabled = true;
	Test.m_Input.m_aSeatToggleVisible[1] = true;
	Test.m_Input.m_aSeatToggleVisible[2] = false;

	float ToggleX = 0.0f, ToggleY = 0.0f;
	CLayout::SeatToggleOffset(1, &ToggleX, &ToggleY);
	// Seat 1 is relative seat 1 for viewer 0, so the hit reports seat 1.
	EXPECT_EQ(HitTestSeatToggle(Test.m_Input, 0, 3, ToggleX, ToggleY), 1);
	EXPECT_EQ(HitTestSeatToggle(Test.m_Input, 0, 3, ToggleX, ToggleY + CLayout::BUTTON_HIT_RADIUS + 24.0f), -1);

	// The hidden seat 2 switch is not clickable.
	float HiddenX = 0.0f, HiddenY = 0.0f;
	CLayout::SeatToggleOffset(2, &HiddenX, &HiddenY);
	EXPECT_EQ(HitTestSeatToggle(Test.m_Input, 0, 3, HiddenX, HiddenY), -1);

	// A spectator and a disabled lobby offer nothing, whatever the target.
	EXPECT_EQ(HitTestSeatToggle(Test.m_Input, -1, 3, ToggleX, ToggleY), -1);
	Test.m_Input.m_SeatTogglesEnabled = false;
	EXPECT_EQ(HitTestSeatToggle(Test.m_Input, 0, 3, ToggleX, ToggleY), -1);

	// The switch sits far away from every card and from the viewer's button row,
	// so the existing press order cannot be ambiguous. A card contributes its
	// whole 64 unit square, so the gap is measured to the nearest point of it.
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		float CardX = 0.0f, CardY = 0.0f;
		CLayout::HandCardOffset(Index, false, &CardX, &CardY);
		EXPECT_GT(CardSquareDistance(CardX, CardY, ToggleX, ToggleY), CLayout::BUTTON_HIT_RADIUS) << "card " << Index;
	}
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
	{
		float ButtonX = 0.0f, ButtonY = 0.0f;
		CLayout::ButtonOffset(Button, &ButtonX, &ButtonY);
		const float Distance = std::sqrt((ToggleX - ButtonX) * (ToggleX - ButtonX) + (ToggleY - ButtonY) * (ToggleY - ButtonY));
		EXPECT_GT(Distance, 2.0f * CLayout::BUTTON_HIT_RADIUS) << "button " << Button;
	}
}

// The AI switch slots are one segment of their own: they never collide with an
// avatar or a card back, and the whole projection still fits the snapshot space.
TEST(DouDizhuPresentation, SeatSwitchSlotsAreDisjoint)
{
	EXPECT_LE(CVisualId::COUNT, MAX_CLIENTS);
	std::set<int> Slots;
	Slots.insert(CVisualId::SeatToggle(1));
	Slots.insert(CVisualId::SeatToggle(2));
	Slots.insert(CVisualId::Hint());
	Slots.insert(CVisualId::Avatar(0));
	Slots.insert(CVisualId::OpponentBack(0, 0));
	for(int Index = 0; Index < CVisualId::BOTTOM_CARDS; Index++)
		Slots.insert(CVisualId::BottomCard(Index));
	for(int Relative = 1; Relative <= CVisualId::SEAT_LABELS; Relative++)
		Slots.insert(CVisualId::SeatLabel(Relative));
	Slots.insert(CVisualId::TableLeave());
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
		Slots.insert(CVisualId::Button(Button));
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		Slots.insert(CVisualId::OwnCard(Index));
		Slots.insert(CVisualId::PlayedCard(Index));
	}
	EXPECT_EQ(Slots.size(), 2u + 1u + 1u + 1u + static_cast<size_t>(CVisualId::BOTTOM_CARDS) +
			static_cast<size_t>(CVisualId::SEAT_LABELS) + 1u + static_cast<size_t>(CVisualId::BUTTONS) +
			2u * static_cast<size_t>(MAX_HAND_CARDS));
}

// Every clickable object of the new, lower layout has to stay inside the default
// cursor distance. A card that sits past it is drawn but cannot be clicked.
TEST(DouDizhuPresentation, WholeLayoutIsInsideTheAimingRadius)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int HandSize = static_cast<int>(Session.Seat(0).m_Hand.size());

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		for(const bool Selected : {false, true})
		{
			float X = 0.0f, Y = 0.0f;
			CLayout::HandCardOffset(Index, Selected, &X, &Y);
			EXPECT_LT(std::sqrt(X * X + Y * Y), 360.0f) << "hand card " << Index;
		}
	}
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::ButtonOffset(Button, &X, &Y);
		EXPECT_LT(std::sqrt(X * X + Y * Y), 360.0f) << "button " << Button;
	}
	for(int Relative = 1; Relative <= 2; Relative++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::SeatToggleOffset(Relative, &X, &Y);
		EXPECT_LT(std::sqrt(X * X + Y * Y), 360.0f) << "seat switch " << Relative;
	}
	// The identity plate sits beside the opponent. It is display only and is not
	// hit tested, so it is deliberately allowed to sit outside the cursor radius:
	// the aiming limit only constrains objects the viewer has to click.
	for(int Relative = 1; Relative <= 2; Relative++)
	{
		float SeatX = 0.0f, SeatY = 0.0f, X = 0.0f, Y = 0.0f;
		CLayout::SeatOffset(Relative, &SeatX, &SeatY);
		CLayout::SeatLabelOffset(Relative, &X, &Y);
		EXPECT_FLOAT_EQ(Y, SeatY) << "seat label " << Relative;
		EXPECT_GT(std::fabs(X - SeatX), 64.0f) << "the plate must not cover the seat";
	}
	// The table LEAVE is clickable, so it does have to be reachable.
	EXPECT_LT(std::sqrt(CLayout::TABLE_LEAVE_X * CLayout::TABLE_LEAVE_X + CLayout::TABLE_LEAVE_Y * CLayout::TABLE_LEAVE_Y), 360.0f)
		<< "the table LEAVE is out of reach";
	EXPECT_LT(std::sqrt(CLayout::HINT_X * CLayout::HINT_X + CLayout::HINT_Y * CLayout::HINT_Y), 360.0f);

	// Every card is still reachable by its own centre in the lower layout.
	for(int Index = 0; Index < HandSize && Index < MAX_HAND_CARDS; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Index, false, &X, &Y);
		EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), Index);
	}
}

// The play row has to sit in the gap between the lowest opponent back row and
// the top of the local tee. The local tee is pinned to the screen centre by the
// camera, so its rendered body covers [-32, 32]; every rendered tee and card is
// 64 units tall. Without this the plays and the opponent hands are drawn behind
// the player's own tee.
TEST(DouDizhuPresentation, TableRowClearsTheLocalTee)
{
	constexpr float HALF_TEE = 32.0f;

	// Lowest drawn edge of the opponent back block: second row centre plus half a
	// card.
	const float BackBottom = CLayout::OTHER_Y + CLayout::OPPONENT_GROUP_BOTTOM;
	const float TableTop = CLayout::TABLE_CENTER_Y - HALF_TEE;
	EXPECT_GT(TableTop, BackBottom) << "the play row must not overlap the opponent backs";

	const float TeeTop = CLayout::OWN_Y - HALF_TEE;
	const float TableBottom = CLayout::TABLE_CENTER_Y + HALF_TEE;
	EXPECT_LT(TableBottom, TeeTop) << "the play row must not overlap the local tee";

	// The deal pile lands on the same row, so the shuffle reads where the play
	// row is instead of on top of the player.
	EXPECT_FLOAT_EQ(CLayout::DEAL_ORIGIN_Y, CLayout::TABLE_CENTER_Y);
}

// One second of thinking per turn, keyed by the turn itself. The gate has to hold
// the first frame, release exactly at the limit, and start over for the next turn
// of the same seat in the same phase.
TEST(DouDizhuPresentation, BotThinkGateHoldsEachTurn)
{
	CBotThinkGate Gate;
	const int Start = 1000;

	// First frame of the turn: the window opens, nothing is applied.
	EXPECT_FALSE(Gate.Ready(1, ESessionState::PLAYING, Start, 1000));
	EXPECT_FALSE(Gate.Ready(1, ESessionState::PLAYING, Start, 1000 + CBotThinkGate::THINK_TICKS - 1));
	EXPECT_EQ(Gate.Remaining(1000 + CBotThinkGate::THINK_TICKS - 1), 1);
	EXPECT_TRUE(Gate.Ready(1, ESessionState::PLAYING, Start, 1000 + CBotThinkGate::THINK_TICKS));
	EXPECT_EQ(Gate.Remaining(1000 + CBotThinkGate::THINK_TICKS), 0);

	// The next turn of the same seat is a new window, even though seat and phase
	// did not change: only the phase start tick marks it.
	const int NextTurn = Start + CBotThinkGate::THINK_TICKS;
	EXPECT_FALSE(Gate.Ready(1, ESessionState::PLAYING, NextTurn, NextTurn));
	EXPECT_TRUE(Gate.Ready(1, ESessionState::PLAYING, NextTurn, NextTurn + CBotThinkGate::THINK_TICKS));

	// A different seat starts its own window instead of inheriting the elapsed
	// one, and so does a different phase.
	EXPECT_FALSE(Gate.Ready(2, ESessionState::PLAYING, NextTurn, NextTurn + 100));
	EXPECT_FALSE(Gate.Ready(2, ESessionState::BIDDING, NextTurn, NextTurn + 100));

	// No seat means no pending window.
	Gate.Ready(-1, ESessionState::PLAYING, NextTurn, NextTurn + 100);
	EXPECT_EQ(Gate.Seat(), -1);
}


// The identity label of a seat is the only place the role of that seat is shown.
// It uses the fully transparent skin, so the tee body itself is invisible and
// only the name plate is drawn; the seat avatar keeps the real player name. Every
// table view lists all three seats: a seated viewer needs its own role as much as
// its opponents' roles, and a spectator has no hand to read a role from, so it
// needs all three.
TEST(DouDizhuPresentation, SeatLabelsShowTheRoleOfEverySeat)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);

	CVisualIdentity aIdentity[MAX_SEATS];
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		aIdentity[Seat].m_Valid = true;
		str_format(aIdentity[Seat].m_aName, sizeof(aIdentity[Seat].m_aName), "player-%d", Seat);
		str_copy(aIdentity[Seat].m_aSkin, "default", sizeof(aIdentity[Seat].m_aSkin));
	}

	// Four views: the three seats and a spectator. ViewerSeat -1 is the spectator.
	for(const int Viewer : {-1, 0, 1, 2})
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_pSeatIdentity = aIdentity;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		ASSERT_EQ(CountRole(Projection, EVisualRole::SEAT_LABEL), 3) << "viewer " << Viewer;
		int LandlordLabels = 0;
		int FarmerLabels = 0;
		std::set<int> LabelSeats;
		std::set<int> LabelIds;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::SEAT_LABEL)
				continue;

			EXPECT_GE(Tee.m_RelativeSeat, 0) << "viewer " << Viewer;
			EXPECT_LE(Tee.m_RelativeSeat, 2) << "viewer " << Viewer;
			// A seated viewer sees the table rotated around itself; a spectator
			// sees relative seat and authoritative seat as the same number.
			const int ExpectedSeat = Viewer >= 0 ? (Viewer + Tee.m_RelativeSeat) % 3 : Tee.m_RelativeSeat;
			EXPECT_EQ(Tee.m_Seat, ExpectedSeat) << "viewer " << Viewer;
			EXPECT_TRUE(LabelSeats.insert(Tee.m_Seat).second) << "seat " << Tee.m_Seat << " labelled twice";
			// The own label owns no dedicated slot: it borrows the first lobby
			// switch, which no table view projects.
			const int ExpectedSlot = Tee.m_RelativeSeat == 0 ? CVisualId::SelfSeatLabel() : CVisualId::SeatLabel(Tee.m_RelativeSeat);
			EXPECT_EQ(Tee.m_Slot, ExpectedSlot) << "viewer " << Viewer;
			EXPECT_TRUE(LabelIds.insert(Tee.m_Id).second) << "duplicate label id " << Tee.m_Id;
			// The label is not a person: it must not reuse the seat identity.
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_transparent");
			EXPECT_EQ(Tee.m_UseCustomColor, 0) << "a custom colour would draw a body";
			EXPECT_EQ(Tee.m_Country, -1) << "a flag would sit on the label plate";
			if(Tee.m_Seat == Landlord)
			{
				EXPECT_STREQ(Tee.m_aName, "LANDLORD");
				LandlordLabels++;
			}
			else
			{
				EXPECT_STREQ(Tee.m_aName, "FARMER");
				FarmerLabels++;
			}

			float ExpectedX = 0.0f, ExpectedY = 0.0f;
			CLayout::SeatLabelOffset(Tee.m_RelativeSeat, &ExpectedX, &ExpectedY);
			EXPECT_FLOAT_EQ(Tee.m_X, ExpectedX) << "viewer " << Viewer;
			EXPECT_FLOAT_EQ(Tee.m_Y, ExpectedY) << "viewer " << Viewer;
			if(Tee.m_RelativeSeat == 0)
			{
				// The own plate sits in the lower left corner, opposite the commit
				// hint, and clear of the hand and of the centre of the view.
				EXPECT_FLOAT_EQ(Tee.m_X, CLayout::SELF_SEAT_LABEL_X);
				EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::SELF_SEAT_LABEL_Y);
				EXPECT_LT(Tee.m_X, 0.0f) << "the own plate belongs on the left";
			}
			else
			{
				// The opponent plate sits beside its seat, not on the card backs.
				float SeatX = 0.0f, SeatY = 0.0f;
				CLayout::SeatOffset(Tee.m_RelativeSeat, &SeatX, &SeatY);
				EXPECT_GT(std::fabs(Tee.m_X - SeatX), 64.0f);
				EXPECT_FLOAT_EQ(Tee.m_Y, SeatY);
			}
		}
		EXPECT_EQ(LabelSeats.size(), 3u) << "viewer " << Viewer;
		EXPECT_EQ(LandlordLabels, 1) << "viewer " << Viewer;
		EXPECT_EQ(FarmerLabels, 2) << "viewer " << Viewer;

		// The avatar of every seat still carries the real name.
		for(int Relative = 0; Relative < 3; Relative++)
		{
			const CVisualTee *pAvatar = FindAvatar(Projection, Relative);
			ASSERT_NE(pAvatar, nullptr) << "viewer " << Viewer << " relative " << Relative;
			EXPECT_STREQ(pAvatar->m_aName, aIdentity[pAvatar->m_Seat].m_aName);
		}
	}
}

// Before the landlord is known no seat has a role, so no view draws a plate: the
// three bottom cards are still face down and nothing about the seats is decided.
TEST(DouDizhuPresentation, SeatLabelsWaitForTheLandlord)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 100 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << aError;
	}
	int Guard = 0;
	while(Session.State() == ESessionState::LOBBY || Session.State() == ESessionState::DEALING)
	{
		ASSERT_LT(++Guard, 100) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	// The deal is over but nobody has bid yet, so there is no landlord to name.
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);
	ASSERT_LT(Session.LandlordSeat(), 0);

	for(const int Viewer : {-1, 0, 1, 2})
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		EXPECT_EQ(CountRole(BuildProjection(Session, Viewer, Test.m_Input), EVisualRole::SEAT_LABEL), 0) << "viewer " << Viewer;
	}
}

// The own label borrows the first lobby switch. That is sound only because a
// table view never projects a switch, so the test pins both halves of the
// contract instead of asserting a global disjointness that does not exist.
TEST(DouDizhuPresentation, SelfSeatLabelBorrowsOnlyAnUnusedSwitchSlot)
{
	EXPECT_EQ(CVisualId::SelfSeatLabel(), CVisualId::SeatToggle(1));

	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	for(const int Viewer : {-1, 0, 1, 2})
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		// The controller disables the switches for both table views; a lobby
		// snapshot is a different builder and never builds a seat label.
		Test.m_Input.m_SeatTogglesEnabled = false;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);
		int Labels = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Slot != CVisualId::SeatToggle(1))
				continue;
			// The only object allowed on the borrowed slot is the own label.
			EXPECT_EQ(Tee.m_Role, EVisualRole::SEAT_LABEL) << "viewer " << Viewer;
			EXPECT_EQ(Tee.m_RelativeSeat, 0) << "viewer " << Viewer;
			Labels++;
		}
		EXPECT_EQ(Labels, 1) << "viewer " << Viewer;
		EXPECT_EQ(CountRole(Projection, EVisualRole::SEAT_LABEL), 3) << "viewer " << Viewer;
	}
}

// While the landlord is undecided the three bottom cards sit face down in the
// middle of the table. Their values are dealt from the tail of the deck and are
// not part of any hand, so a leaked skin would be directly visible.
TEST(DouDizhuPresentation, BottomCardsStayFaceDownUntilTheLandlordIsKnown)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 100 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << aError;
	}
	int Guard = 0;
	while(Session.State() == ESessionState::LOBBY || Session.State() == ESessionState::DEALING)
	{
		ASSERT_LT(++Guard, 100) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);
	ASSERT_LT(Session.LandlordSeat(), 0);

	// Skins of the three hidden cards, which no projected object may carry yet.
	std::set<std::string> BottomSkins;
	for(const CCard &Card : Session.BottomCards())
	{
		char aSkin[MAX_SKIN_LENGTH] = "";
		FormatSkinName(Card, aSkin, sizeof(aSkin));
		BottomSkins.insert(aSkin);
	}
	ASSERT_EQ(static_cast<int>(BottomSkins.size()), CVisualId::BOTTOM_CARDS);

	float ExpectedX = 0.0f, ExpectedY = 0.0f;
	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		ASSERT_EQ(CountRole(Projection, EVisualRole::BOTTOM_CARD), CVisualId::BOTTOM_CARDS) << "viewer " << Viewer;
		std::set<int> Indices;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role == EVisualRole::BOTTOM_CARD)
			{
				EXPECT_STREQ(Tee.m_aSkin, "ddz1_back") << "a bottom card leaked a face";
				EXPECT_EQ(Tee.m_aName[0], '\0');
				EXPECT_EQ(Tee.m_Seat, -1);
				EXPECT_EQ(Tee.m_Slot, CVisualId::BottomCard(Tee.m_CardIndex));
				EXPECT_TRUE(Indices.insert(Tee.m_CardIndex).second);
				CLayout::TableCardOffset(Tee.m_CardIndex, CVisualId::BOTTOM_CARDS, &ExpectedX, &ExpectedY);
				EXPECT_FLOAT_EQ(Tee.m_X, ExpectedX);
				EXPECT_FLOAT_EQ(Tee.m_Y, ExpectedY);
				EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::TABLE_CENTER_Y);
				continue;
			}
			EXPECT_EQ(BottomSkins.count(Tee.m_aSkin), 0u)
				<< "role " << VisualRoleName(Tee.m_Role) << " carries a bottom card skin";
		}
		EXPECT_EQ(Indices, (std::set<int>{0, 1, 2})) << "viewer " << Viewer;
	}
}

// Once the landlord exists the same three objects stay face up in the centre for
// the BOTTOM_REVEAL hold, then travel from the table centre into the landlord's
// hand after delivery. They keep their ids during the flight so the client
// interpolates instead of teleporting them.
TEST(DouDizhuPresentation, BottomCardsFlyToTheLandlord)
{
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		ASSERT_TRUE(Session.SetSeatClient(Seat, 100 + Seat));
		Session.SetConnected(Seat, true);
	}
	for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
	{
		char aError[128] = "";
		ASSERT_TRUE(Session.Ready(Seat, aError, sizeof(aError))) << aError;
	}
	int Guard = 0;
	while(Session.State() == ESessionState::LOBBY || Session.State() == ESessionState::DEALING)
	{
		ASSERT_LT(++Guard, 100) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	ASSERT_EQ(Session.State(), ESessionState::BIDDING);
	char aError[128] = "";
	ASSERT_TRUE(Session.Bid(Session.ActingSeat(), 3, aError, sizeof(aError))) << aError;
	Guard = 0;
	while(Session.State() == ESessionState::ROBBING)
	{
		ASSERT_LT(++Guard, 20) << "stuck robbing";
		ASSERT_TRUE(Session.DeclineRob(Session.ActingSeat(), aError, sizeof(aError))) << aError;
	}

	// Phase one: the landlord is known, the bottom cards are public faces on the
	// table, and they do not move while the session holds in BOTTOM_REVEAL.
	ASSERT_EQ(Session.State(), ESessionState::BOTTOM_REVEAL) << "state " << SessionStateName(Session.State());
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	const int Assigned = Session.LandlordAssignedTick();
	ASSERT_GE(Assigned, 0);
	EXPECT_FALSE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)17);
	ASSERT_EQ(static_cast<int>(Session.BottomCards().size()), CVisualId::BOTTOM_CARDS);

	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		const int RelativeLandlord = Viewer < 0 ? Landlord : RelativeSeat(Landlord, Viewer, 3);
		for(const int ProbeTick : {Assigned, Assigned + 1})
		{
			CTestInput Probe;
			Probe.SyncWithSession(Session);
			Probe.m_Input.m_SessionTick = ProbeTick;
			const CProjection Projection = BuildProjection(Session, Viewer, Probe.m_Input);
			int Count = 0;
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role != EVisualRole::BOTTOM_CARD)
					continue;
				Count++;
				char aSkin[MAX_SKIN_LENGTH] = "";
				FormatSkinName(Session.BottomCards()[Tee.m_CardIndex], aSkin, sizeof(aSkin));
				EXPECT_STREQ(Tee.m_aSkin, aSkin);
				EXPECT_EQ(Tee.m_Seat, Landlord);
				EXPECT_EQ(Tee.m_RelativeSeat, RelativeLandlord);
				float CentreX = 0.0f, CentreY = 0.0f;
				CLayout::TableCardOffset(Tee.m_CardIndex, CVisualId::BOTTOM_CARDS, &CentreX, &CentreY);
				EXPECT_FLOAT_EQ(Tee.m_X, CentreX) << "the hold moves the card before delivery";
				EXPECT_FLOAT_EQ(Tee.m_Y, CentreY);
			}
			EXPECT_EQ(Count, CVisualId::BOTTOM_CARDS) << "viewer " << Viewer << " tick " << ProbeTick;
		}
	}

	// Phase two: delivery hands the three cards to the landlord and starts the
	// flight window anchored on BottomDeliveredTick.
	Guard = 0;
	while(Session.State() == ESessionState::BOTTOM_REVEAL)
	{
		ASSERT_LT(++Guard, 200) << "stuck in " << SessionStateName(Session.State());
		Session.Tick();
	}
	ASSERT_EQ(Session.State(), ESessionState::REVEAL) << "state " << SessionStateName(Session.State());
	EXPECT_TRUE(Session.BottomCardsDelivered());
	EXPECT_EQ(Session.Seat(Landlord).m_Hand.size(), (size_t)20);
	const int Delivered = Session.BottomDeliveredTick();
	ASSERT_GT(Delivered, Assigned);

	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		const int RelativeLandlord = RelativeSeat(Landlord, Viewer, 3);
		float TargetX = 0.0f, TargetY = 0.0f;
		if(RelativeLandlord == 0)
		{
			// The viewer is the landlord: the cards join the face up hand.
			TargetX = CLayout::OWN_X;
			TargetY = CLayout::HAND_Y;
		}
		else
		{
			CLayout::OpponentBackOffset(RelativeLandlord, 0, 1, &TargetX, &TargetY);
		}

		const auto BottomAt = [&](int SessionTick, std::vector<CVisualTee> *pOut) {
			CTestInput Probe;
			Probe.SyncWithSession(Session);
			Probe.m_Input.m_SessionTick = SessionTick;
			const CProjection Projection = BuildProjection(Session, Viewer, Probe.m_Input);
			pOut->clear();
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role == EVisualRole::BOTTOM_CARD)
					pOut->push_back(Tee);
			}
		};

		std::vector<CVisualTee> Start, Mid, End, After;
		BottomAt(Delivered, &Start);
		ASSERT_EQ(static_cast<int>(Start.size()), CVisualId::BOTTOM_CARDS) << "viewer " << Viewer;
		for(const CVisualTee &Tee : Start)
		{
			// The face is public now, and it is the skin of the real card.
			char aSkin[MAX_SKIN_LENGTH] = "";
			FormatSkinName(Session.BottomCards()[Tee.m_CardIndex], aSkin, sizeof(aSkin));
			EXPECT_STREQ(Tee.m_aSkin, aSkin);
			EXPECT_EQ(Tee.m_Seat, Landlord);
			EXPECT_EQ(Tee.m_RelativeSeat, RelativeLandlord);
			float CentreX = 0.0f, CentreY = 0.0f;
			CLayout::TableCardOffset(Tee.m_CardIndex, CVisualId::BOTTOM_CARDS, &CentreX, &CentreY);
			EXPECT_NEAR(Tee.m_X, CentreX, 1.0f) << "the flight does not start in the centre";
			EXPECT_NEAR(Tee.m_Y, CentreY, 1.0f);
		}

		BottomAt(Delivered + 8, &Mid);
		ASSERT_EQ(static_cast<int>(Mid.size()), CVisualId::BOTTOM_CARDS);
		BottomAt(Delivered + 15, &End);
		ASSERT_EQ(static_cast<int>(End.size()), CVisualId::BOTTOM_CARDS);
		for(const CVisualTee &Tee : End)
		{
			// One tick before the window closes the flight sits at progress 15/16, so
			// the card is still short of the target by one tick of travel: at most
			// 300/16 = 18.75 units on Y and 194/16 = 12.1 on X.
			EXPECT_NEAR(Tee.m_X, TargetX, 16.0f) << "the flight does not reach the landlord";
			EXPECT_NEAR(Tee.m_Y, TargetY, 24.0f);
		}

		// The flight is monotone towards the target, and it ends: the cards are
		// part of the hand after it, so a permanent copy would double them.
		for(size_t Index = 0; Index < Mid.size() && Index < End.size(); Index++)
		{
			const float StartDistance = std::fabs(TargetX - Start[Index].m_X) + std::fabs(TargetY - Start[Index].m_Y);
			const float MidDistance = std::fabs(TargetX - Mid[Index].m_X) + std::fabs(TargetY - Mid[Index].m_Y);
			const float EndDistance = std::fabs(TargetX - End[Index].m_X) + std::fabs(TargetY - End[Index].m_Y);
			EXPECT_LT(MidDistance, StartDistance + 0.01f);
			EXPECT_LE(EndDistance, MidDistance + 0.01f);
		}
		BottomAt(Delivered + 16, &After);
		EXPECT_EQ(After.size(), 0u) << "the reveal objects outlive the animation";
	}

	// A spectator sees the same public reveal without any card face of a hand.
	CTestInput Probe;
	Probe.SyncWithSession(Session);
	Probe.m_Input.m_SessionTick = Delivered + 8;
	const CProjection Public = BuildProjection(Session, -1, Probe.m_Input);
	EXPECT_EQ(CountRole(Public, EVisualRole::BOTTOM_CARD), CVisualId::BOTTOM_CARDS);
	EXPECT_EQ(CountRole(Public, EVisualRole::CARD_FACE), 0);
}

// The table's own LEAVE is a separate object, not a fifth phase button: BIDDING
// uses all four phase slots. It sits away from the hand, the buttons and the
// hint, so a press can only mean one thing.
TEST(DouDizhuPresentation, DelegateButtonSitsAboveLeaveAndClearOfPlayArea)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	CTestInput Test;
	Test.SyncWithSession(Session);
	Test.m_Input.m_DelegateButtonEnabled = true;
	Test.m_Input.m_pDelegateButtonLabel = "Auto";
	const CProjection AutoProjection = BuildProjection(Session, 0, Test.m_Input);
	const CVisualTee *pButton = nullptr;
	for(const CVisualTee &Tee : AutoProjection.m_Tees)
	{
		if(Tee.m_Slot == CVisualId::DelegateButton())
			pButton = &Tee;
	}
	ASSERT_NE(pButton, nullptr);
	EXPECT_EQ(pButton->m_Role, EVisualRole::BUTTON);
	EXPECT_STREQ(pButton->m_aSkin, "ddz1_button_auto");
	EXPECT_FLOAT_EQ(pButton->m_X, CLayout::DELEGATE_BUTTON_X);
	EXPECT_FLOAT_EQ(pButton->m_Y, CLayout::DELEGATE_BUTTON_Y);
	EXPECT_TRUE(HitTestDelegateButton(Test.m_Input, CLayout::DELEGATE_BUTTON_X, CLayout::DELEGATE_BUTTON_Y));
	EXPECT_FALSE(HitTestDelegateButton(Test.m_Input, CLayout::DELEGATE_BUTTON_X,
		CLayout::DELEGATE_BUTTON_Y + CLayout::BUTTON_HIT_RADIUS + 8.0f));

	// Placed directly above LEAVE in the same right-hand column: same x, lower y,
	// with the two hit circles separated by more than a diameter.
	EXPECT_FLOAT_EQ(CLayout::DELEGATE_BUTTON_X, CLayout::TABLE_LEAVE_X);
	EXPECT_LT(CLayout::DELEGATE_BUTTON_Y, CLayout::TABLE_LEAVE_Y);
	EXPECT_GT(CLayout::TABLE_LEAVE_Y - CLayout::DELEGATE_BUTTON_Y, 2.0f * CLayout::BUTTON_HIT_RADIUS);

	// The old location on the shared table play row (y = TABLE_CENTER_Y) covered
	// played cards; it must now stay clear of that row.
	EXPECT_GT(std::fabs(CLayout::DELEGATE_BUTTON_Y - CLayout::TABLE_CENTER_Y), CLayout::BUTTON_HIT_RADIUS);
	// Clear of the commit hint line at HINT_X/HINT_Y = (300, 90) and the phase row.
	const float HintDistance = std::sqrt((CLayout::HINT_X - CLayout::DELEGATE_BUTTON_X) * (CLayout::HINT_X - CLayout::DELEGATE_BUTTON_X) +
		(CLayout::HINT_Y - CLayout::DELEGATE_BUTTON_Y) * (CLayout::HINT_Y - CLayout::DELEGATE_BUTTON_Y));
	EXPECT_GT(HintDistance, 2.0f * CLayout::BUTTON_HIT_RADIUS);

	// Clear of every hand card position, both plain and selected (lifted).
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		for(const bool Selected : {false, true})
		{
			float CardX = 0.0f, CardY = 0.0f;
			CLayout::HandCardOffset(Index, Selected, &CardX, &CardY);
			EXPECT_GT(CardSquareDistance(CardX, CardY, CLayout::DELEGATE_BUTTON_X, CLayout::DELEGATE_BUTTON_Y),
				CLayout::BUTTON_HIT_RADIUS) << "card " << Index << (Selected ? " selected" : "");
		}
	}

	// The delegate button must not overlap the phase buttons, LEAVE, the hint,
	// the play row or the viewer's identity plate.
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
	{
		float ButtonX = 0.0f, ButtonY = 0.0f;
		CLayout::ButtonOffset(Button, &ButtonX, &ButtonY);
		const float Distance = std::sqrt((ButtonX - CLayout::DELEGATE_BUTTON_X) * (ButtonX - CLayout::DELEGATE_BUTTON_X) +
			(ButtonY - CLayout::DELEGATE_BUTTON_Y) * (ButtonY - CLayout::DELEGATE_BUTTON_Y));
		EXPECT_GT(Distance, 2.0f * CLayout::BUTTON_HIT_RADIUS) << "button " << Button;
	}
	const float LeaveDistance = std::sqrt((CLayout::TABLE_LEAVE_X - CLayout::DELEGATE_BUTTON_X) * (CLayout::TABLE_LEAVE_X - CLayout::DELEGATE_BUTTON_X) +
		(CLayout::TABLE_LEAVE_Y - CLayout::DELEGATE_BUTTON_Y) * (CLayout::TABLE_LEAVE_Y - CLayout::DELEGATE_BUTTON_Y));
	EXPECT_GT(LeaveDistance, 2.0f * CLayout::BUTTON_HIT_RADIUS);
	const float SelfLabelDistance = std::sqrt((CLayout::SELF_SEAT_LABEL_X - CLayout::DELEGATE_BUTTON_X) * (CLayout::SELF_SEAT_LABEL_X - CLayout::DELEGATE_BUTTON_X) +
		(CLayout::SELF_SEAT_LABEL_Y - CLayout::DELEGATE_BUTTON_Y) * (CLayout::SELF_SEAT_LABEL_Y - CLayout::DELEGATE_BUTTON_Y));
	EXPECT_GT(SelfLabelDistance, 2.0f * CLayout::BUTTON_HIT_RADIUS);
	EXPECT_LT(std::sqrt(CLayout::DELEGATE_BUTTON_X * CLayout::DELEGATE_BUTTON_X + CLayout::DELEGATE_BUTTON_Y * CLayout::DELEGATE_BUTTON_Y), 360.0f);

	// Resume label follows the same slot and switches the skin.
	Test.m_Input.m_pDelegateButtonLabel = "Resume";
	const CProjection ResumeProjection = BuildProjection(Session, 0, Test.m_Input);
	bool FoundResume = false;
	for(const CVisualTee &Tee : ResumeProjection.m_Tees)
	{
		if(Tee.m_Slot == CVisualId::DelegateButton())
		{
			FoundResume = true;
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_button_resume");
		}
	}
	EXPECT_TRUE(FoundResume);

	// Disabled by default and never drawn in spectator view.
	Test.m_Input.m_DelegateButtonEnabled = false;
	Test.m_Input.m_pDelegateButtonLabel = "Auto";
	EXPECT_EQ(CountRole(BuildProjection(Session, 0, Test.m_Input), EVisualRole::BUTTON), 0);
	EXPECT_FALSE(HitTestDelegateButton(Test.m_Input, CLayout::DELEGATE_BUTTON_X, CLayout::DELEGATE_BUTTON_Y));
	Test.m_Input.m_DelegateButtonEnabled = true;
	EXPECT_EQ(CountRole(BuildProjection(Session, -1, Test.m_Input), EVisualRole::BUTTON), 0);
}

TEST(DouDizhuPresentation, TableLeaveIsSeparateFromThePhaseButtons)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	CTestInput Test;
	Test.SyncWithSession(Session);
	Test.m_Input.m_TableLeaveEnabled = true;
	const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);

	const CVisualTee *pLeave = nullptr;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Slot != CVisualId::TableLeave())
			continue;
		pLeave = &Tee;
	}
	ASSERT_NE(pLeave, nullptr);
	EXPECT_EQ(pLeave->m_Role, EVisualRole::BUTTON);
	EXPECT_STREQ(pLeave->m_aSkin, "ddz1_button_leave");
	EXPECT_EQ(pLeave->m_Seat, -1);

	// The slot is its own, outside the four phase button slots.
	EXPECT_EQ(CVisualId::TableLeave(), CVisualId::Button(0) + CVisualId::BUTTONS + CVisualId::HINTS +
			CVisualId::BOTTOM_CARDS + CVisualId::SEAT_LABELS);

	// Hit testing follows the enable flag, and the hit region is clear of every
	// other clickable object of the table.
	EXPECT_TRUE(HitTestTableLeave(Test.m_Input, CLayout::TABLE_LEAVE_X, CLayout::TABLE_LEAVE_Y));
	EXPECT_FALSE(HitTestTableLeave(Test.m_Input, CLayout::TABLE_LEAVE_X,
		CLayout::TABLE_LEAVE_Y + CLayout::BUTTON_HIT_RADIUS + 8.0f));
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		float CardX = 0.0f, CardY = 0.0f;
		CLayout::HandCardOffset(Index, false, &CardX, &CardY);
		EXPECT_GT(CardSquareDistance(CardX, CardY, CLayout::TABLE_LEAVE_X, CLayout::TABLE_LEAVE_Y),
			CLayout::BUTTON_HIT_RADIUS) << "card " << Index;
	}
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
	{
		float ButtonX = 0.0f, ButtonY = 0.0f;
		CLayout::ButtonOffset(Button, &ButtonX, &ButtonY);
		const float Distance = std::sqrt((ButtonX - CLayout::TABLE_LEAVE_X) * (ButtonX - CLayout::TABLE_LEAVE_X) +
			(ButtonY - CLayout::TABLE_LEAVE_Y) * (ButtonY - CLayout::TABLE_LEAVE_Y));
		EXPECT_GT(Distance, 2.0f * CLayout::BUTTON_HIT_RADIUS) << "button " << Button;
	}
	const float HintDistance = std::sqrt((CLayout::HINT_X - CLayout::TABLE_LEAVE_X) * (CLayout::HINT_X - CLayout::TABLE_LEAVE_X) +
		(CLayout::HINT_Y - CLayout::TABLE_LEAVE_Y) * (CLayout::HINT_Y - CLayout::TABLE_LEAVE_Y));
	EXPECT_GT(HintDistance, 2.0f * CLayout::BUTTON_HIT_RADIUS);
	EXPECT_LT(std::sqrt(CLayout::TABLE_LEAVE_X * CLayout::TABLE_LEAVE_X + CLayout::TABLE_LEAVE_Y * CLayout::TABLE_LEAVE_Y), 360.0f);

	// A disabled button is neither drawn nor hit tested, and a spectator never
	// gets the table's one: its LEAVE is the spectator button.
	Test.m_Input.m_TableLeaveEnabled = false;
	EXPECT_EQ(CountRole(BuildProjection(Session, 0, Test.m_Input), EVisualRole::BUTTON), 0);
	EXPECT_FALSE(HitTestTableLeave(Test.m_Input, CLayout::TABLE_LEAVE_X, CLayout::TABLE_LEAVE_Y));
	EXPECT_EQ(CountRole(BuildProjection(Session, -1, Test.m_Input), EVisualRole::BUTTON), 0);
}

// A press that is still held while the view changes must not replay as a new
// press on the next view. Fire is a wrapping counter, so clearing the remembered
// value alone turns a held button into a fresh edge.
TEST(DouDizhuPresentation, InputClickGateDropsAnInterruptedGesture)
{
	CNetObj_PlayerInput Prev = {};
	CNetObj_PlayerInput Held = {};
	Held.m_Fire = 1;

	CInputClickGate Gate;
	Gate.RequireRelease();
	// The client never released: only odd counter values are held states, and the
	// counter keeps advancing through them. Every one of these is a real press
	// edge of the wrapping counter, so a gate that reopened early would fire here.
	for(const int Fire : {1, 3, 5, 7, 9})
	{
		Held.m_Fire = Fire;
		Gate.Observe(Held);
		EXPECT_FALSE(Gate.Pressed(Prev, Held)) << "fire " << Fire;
		Prev = Held;
	}

	// The release packet only unlocks; it is not itself a press. Reopening at
	// the release is what makes the next press measurable.
	CNetObj_PlayerInput Released = {};
	Gate.Observe(Released);
	EXPECT_FALSE(Gate.Pressed(Prev, Released));
	Prev = Released;

	// After the release, a real click works again.
	CNetObj_PlayerInput Clicked = {};
	Clicked.m_Fire = 1;
	Gate.Observe(Clicked);
	EXPECT_TRUE(Gate.Pressed(Prev, Clicked));
	Prev = Clicked;

	// A held counter without a new edge is one press, exactly like CountInput.
	CNetObj_PlayerInput StillHeld = Clicked;
	StillHeld.m_Fire = 2;
	Gate.Observe(StillHeld);
	EXPECT_FALSE(Gate.Pressed(Prev, StillHeld));

	// A gate that never asked for a release behaves like plain edge detection.
	CInputClickGate Fresh;
	CNetObj_PlayerInput Zero = {};
	CNetObj_PlayerInput One = {};
	One.m_Fire = 1;
	EXPECT_TRUE(Fresh.Pressed(Zero, One));
	EXPECT_FALSE(Fresh.Pressed(One, One));
}

// Chat, menu and scoreboard focus keep the click gate armed instead of feeding
// UI packets into Observe(): closing chat with Enter must not press the button
// under the cursor, while a real click right after UI exit still works.
TEST(DouDizhuPresentation, InputClickGateRejectsChatCloseUntilRelease)
{
	CInputClickGate Gate;
	CNetObj_PlayerInput Prev = {};
	// UI gains focus; every focused packet re-arms the gate and is not observed.
	Gate.RequireRelease();
	Gate.RequireRelease();

	// Closing chat with Enter sends the unchanged even counter (4) while the
	// cached neutralized packet carried 0. Re-basing on this frame drops it.
	CNetObj_PlayerInput Closed = {};
	Closed.m_Fire = 4;
	Gate.Observe(Closed);
	EXPECT_FALSE(Gate.Pressed(Prev, Closed));

	// A click that happened inside the chat session (counter changed to 6) also
	// cannot become a press when the chat closes.
	CInputClickGate Changed;
	Changed.RequireRelease();
	CNetObj_PlayerInput InsideUi = {};
	InsideUi.m_Fire = 2;
	Changed.RequireRelease();
	CNetObj_PlayerInput Exit = {};
	Exit.m_Fire = 6;
	Changed.Observe(Exit);
	EXPECT_FALSE(Changed.Pressed(Prev, Exit));

	// After the exit frame, a genuine click is recognized again.
	CNetObj_PlayerInput Click = {};
	Click.m_Fire = 7;
	Changed.Observe(Click);
	EXPECT_TRUE(Changed.Pressed(Exit, Click));

	// A button still held across UI exit stays dropped until it is released.
	CInputClickGate HeldGate;
	HeldGate.RequireRelease();
	CNetObj_PlayerInput Held = {};
	Held.m_Fire = 3;
	HeldGate.Observe(Held);
	EXPECT_FALSE(HeldGate.Pressed(Prev, Held));
	CNetObj_PlayerInput Released = {};
	Released.m_Fire = 4;
	HeldGate.Observe(Released);
	EXPECT_FALSE(HeldGate.Pressed(Held, Released));
	CNetObj_PlayerInput NextClick = {};
	NextClick.m_Fire = 5;
	HeldGate.Observe(NextClick);
	EXPECT_TRUE(HeldGate.Pressed(Released, NextClick));

	// Jump uses the hold gate with the same UI-focus behaviour.
	CInputHoldGate HoldGate;
	HoldGate.RequireRelease();
	CNetObj_PlayerInput HeldJump = {};
	HeldJump.m_Jump = 1;
	HoldGate.Observe(HeldJump);
	EXPECT_FALSE(HoldGate.Pressed(Prev, HeldJump));
	CNetObj_PlayerInput ReleasedJump = {};
	HoldGate.Observe(ReleasedJump);
	EXPECT_FALSE(HoldGate.Pressed(HeldJump, ReleasedJump));
	CNetObj_PlayerInput ClickJump = {};
	ClickJump.m_Jump = 1;
	HoldGate.Observe(ClickJump);
	EXPECT_TRUE(HoldGate.Pressed(ReleasedJump, ClickJump));
}

// The keys that are booleans instead of counters need the same treatment: a jump
// held across a view change must not count as a new jump.
TEST(DouDizhuPresentation, InputHoldGateDropsAnInterruptedHold)
{
	CNetObj_PlayerInput Prev = {};
	CNetObj_PlayerInput Held = {};
	Held.m_Jump = 1;

	CInputHoldGate Gate;
	Gate.RequireRelease();
	Gate.Observe(Held);
	EXPECT_FALSE(Gate.Pressed(Prev, Held)) << "a held jump crossed the view change";
	Prev = Held;
	// Still held on the next packet: still not a press.
	Gate.Observe(Held);
	EXPECT_FALSE(Gate.Pressed(Prev, Held));

	CNetObj_PlayerInput Released = {};
	Gate.Observe(Released);
	EXPECT_FALSE(Gate.Pressed(Prev, Released));
	Prev = Released;

	CNetObj_PlayerInput Pressed = {};
	Pressed.m_Jump = 1;
	Gate.Observe(Pressed);
	EXPECT_TRUE(Gate.Pressed(Prev, Pressed));

	CInputHoldGate Fresh;
	CNetObj_PlayerInput Zero = {};
	CNetObj_PlayerInput One = {};
	One.m_Jump = 1;
	EXPECT_TRUE(Fresh.Pressed(Zero, One));
}

// The new presentation slots are one segment each: the three bottom cards, the
// two identity labels and the table LEAVE never collide with each other, with a
// button, or with an avatar, and the whole slot map still fits one snapshot.
TEST(DouDizhuPresentation, NewPresentationSlotsAreDisjoint)
{
	EXPECT_LE(CVisualId::COUNT, MAX_CLIENTS);
	// The new segments have to fit next to the old ones without dropping a slot:
	// the resource room borrows them all, and borrowing must stay possible.
	EXPECT_EQ(CVisualId::COUNT, CVisualId::OWN_CARDS + CVisualId::PLAYED_CARDS + CVisualId::BUTTONS +
			CVisualId::HINTS + CVisualId::BOTTOM_CARDS + CVisualId::SEAT_LABELS + CVisualId::TABLE_LEAVES +
			CVisualId::SEAT_TOGGLES + CVisualId::AVATARS + CVisualId::CHAT_HEADS + CVisualId::OPPONENT_BACKS +
			CVisualId::SPECTATOR_SLOTS);
	// 20 + 20 + 4 + 1 + 3 + 2 + 1 + 3 + 3 + 4 + 60 + 6. The last segment is the
	// spectator row, and the total has to stay one below the client id space
	// because the viewer keeps its own real client id.
	EXPECT_EQ(CVisualId::COUNT, 127);
	EXPECT_EQ(CVisualId::SPECTATOR_SLOTS, 6);

	std::set<int> Slots;
	Slots.insert(CVisualId::Hint());
	Slots.insert(CVisualId::TableLeave());
	Slots.insert(CVisualId::Avatar(0));
	Slots.insert(CVisualId::ChatHead(0));
	Slots.insert(CVisualId::SeatToggle(1));
	Slots.insert(CVisualId::OpponentBack(0, 0));
	for(int Index = 0; Index < CVisualId::BOTTOM_CARDS; Index++)
		Slots.insert(CVisualId::BottomCard(Index));
	for(int Relative = 1; Relative <= CVisualId::SEAT_LABELS; Relative++)
		Slots.insert(CVisualId::SeatLabel(Relative));
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
		Slots.insert(CVisualId::Button(Button));
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		Slots.insert(CVisualId::OwnCard(Index));
		Slots.insert(CVisualId::PlayedCard(Index));
	}
	// 1 + 1 + 1 + 1 + 1 + 1 + 3 + 2 + 4 + 40 = 55 distinct slots.
	EXPECT_EQ(Slots.size(), 55u);
	// Six spectator positions, all distinct from each other and from the rest.
	for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
	{
		const int Slot = CVisualId::Spectator(Index);
		EXPECT_GE(Slot, 0) << "spectator slot " << Index;
		EXPECT_LT(Slot, CVisualId::COUNT) << "spectator slot " << Index;
		EXPECT_TRUE(Slots.insert(Slot).second) << "spectator slot " << Index << " collides";
	}
	EXPECT_EQ(Slots.size(), 55u + static_cast<size_t>(CVisualId::SPECTATOR_SLOTS));

	// The three new segments are contiguous and in the documented order, so a
	// reader can compute a slot by hand.
	EXPECT_EQ(CVisualId::BottomCard(0), CVisualId::Button(0) + CVisualId::BUTTONS + CVisualId::HINTS);
	EXPECT_EQ(CVisualId::BottomCard(CVisualId::BOTTOM_CARDS - 1) + 1, CVisualId::SeatLabel(1));
	EXPECT_EQ(CVisualId::SeatLabel(CVisualId::SEAT_LABELS) + 1, CVisualId::TableLeave());
	EXPECT_EQ(CVisualId::TableLeave() + 1, CVisualId::SeatToggle(1));
	// The watcher row follows the chat stand-ins, and the opponent backs follow
	// the watcher row: a crowded server therefore loses card backs, never
	// watchers.
	EXPECT_EQ(CVisualId::Spectator(0), CVisualId::ChatHead(CVisualId::CHAT_HEADS - 1) + 1);
	EXPECT_EQ(CVisualId::OpponentBack(0, 0), CVisualId::Spectator(CVisualId::SPECTATOR_SLOTS - 1) + 1);
	EXPECT_EQ(CVisualId::OpponentBack(CVisualId::OPPONENT_BACK_SLOTS - 1, MAX_OPPONENT_BACKS - 1) + 1, CVisualId::COUNT);

	// A seated viewer labels its two opponents; relative seat 0 is the viewer,
	// which reads its own role from its hand. The table itself is three seats, so
	// two labels and three avatars are the whole requirement: MAX_SEATS is only
	// the storage capacity of the seat array.
	EXPECT_EQ(CVisualId::SEAT_LABELS, 2);
	EXPECT_EQ(CVisualId::AVATARS, 3);
	EXPECT_EQ(CVisualId::SEAT_TOGGLES, 3);
}

// A spectator input is a viewer without a seat, so every seat related field
// stays empty and only the watcher list and the LEAVE button carry content.
CTestInput MakeSpectatorInput(int SpectatorCount)
{
	CTestInput Test;
	Test.m_Input.m_SpectatorView = true;
	Test.m_Input.m_SpectatorCount = SpectatorCount;
	Test.m_Input.m_TableLeaveEnabled = false;
	Test.m_Input.m_SeatTogglesEnabled = false;
	// The spectator view offers exactly one button, its own LEAVE, in slot 1.
	Test.m_Input.m_aButtons[1] = true;
	Test.m_Input.m_apButtonNames[1] = "Leave";
	return Test;
}

void FillSpectator(CTestInput &Test, int Count)
{
	for(int Index = 0; Index < Count && Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		CSpectatorVisual &Visual = Test.m_Input.m_aSpectators[Index];
		Visual.m_ClientId = 10 + Index;
		Visual.m_Identity.m_Valid = true;
		char aName[MAX_NAME_LENGTH];
		str_format(aName, sizeof(aName), "watcher%d", Index);
		str_copy(Visual.m_Identity.m_aName, aName, sizeof(Visual.m_Identity.m_aName));
		char aSkin[MAX_SKIN_LENGTH];
		str_format(aSkin, sizeof(aSkin), "skin%d", Index);
		str_copy(Visual.m_Identity.m_aSkin, aSkin, sizeof(Visual.m_Identity.m_aSkin));
		Visual.m_TargetX = 0.0f;
		Visual.m_TargetY = 1.0f;
		Visual.m_Direction = (Index % 2 == 0) ? 1 : -1;
		Visual.m_Jumped = Index == 2 ? 3 : 0;
		Visual.m_Weapon = Index == 1 ? WEAPON_GUN : 0;
		Visual.m_Emote = EMOTE_NORMAL;
		Visual.m_AttackTick = Index == 1 ? 17 : 0;
		// The list shows the long lived bean total of the watcher, not a position
		// number, so a distinct value per entry proves where the score comes from.
		Visual.m_Points = static_cast<int64_t>(Index + 1) * 100;
	}
}

std::vector<const CVisualTee *> SpectatorTees(const CProjection &Projection)
{
	std::vector<const CVisualTee *> Tees;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::SPECTATOR_AVATAR)
			Tees.push_back(&Tee);
	}
	std::sort(Tees.begin(), Tees.end(), [](const CVisualTee *pLeft, const CVisualTee *pRight) {
		return pLeft->m_CardIndex < pRight->m_CardIndex;
	});
	return Tees;
}

// The spectator LEAVE sits in the same lower right corner as the table's own
// LEAVE, and it uses the one shared mapping: drawing, hit testing and the
// acceptance driver must never disagree about where the button is.
TEST(DouDizhuPresentation, SpectatorLeaveUsesSharedTableCorner)
{
	CTestInput Test = MakeSpectatorInput(0);
	const CProjection Projection = BuildProjection(CTableSession(), -1, Test.m_Input);

	std::vector<const CVisualTee *> Leaves;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::BUTTON)
			Leaves.push_back(&Tee);
	}
	ASSERT_EQ(Leaves.size(), 1u);
	EXPECT_EQ(Leaves[0]->m_Slot, CVisualId::Button(1));
	EXPECT_STREQ(Leaves[0]->m_aSkin, "ddz1_button_leave");
	EXPECT_FLOAT_EQ(Leaves[0]->m_X, CLayout::TABLE_LEAVE_X);
	EXPECT_FLOAT_EQ(Leaves[0]->m_Y, CLayout::TABLE_LEAVE_Y);
	EXPECT_FLOAT_EQ(CLayout::SPECTATOR_LEAVE_X, CLayout::TABLE_LEAVE_X);
	EXPECT_FLOAT_EQ(CLayout::SPECTATOR_LEAVE_Y, CLayout::TABLE_LEAVE_Y);
	// Clear of the centre seat's card backs, which is the reason it moved.
	EXPECT_LT(Leaves[0]->m_Y - (CLayout::HAND_Y + CLayout::HAND_ROW_STEP_Y), CLayout::BUTTON_HIT_RADIUS + 60.0f);

	// The same point is what the shared position function returns, and what both
	// hit tests accept; the old centre row position must no longer hit anything.
	float ButtonX = 0.0f, ButtonY = 0.0f;
	ButtonPosition(Test.m_Input, 1, &ButtonX, &ButtonY);
	EXPECT_FLOAT_EQ(ButtonX, CLayout::TABLE_LEAVE_X);
	EXPECT_FLOAT_EQ(ButtonY, CLayout::TABLE_LEAVE_Y);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY), 1);
	EXPECT_TRUE(HitTestSpectatorLeave(Test.m_Input, CLayout::SPECTATOR_LEAVE_X, CLayout::SPECTATOR_LEAVE_Y));
	EXPECT_FALSE(HitTestSpectatorLeave(Test.m_Input, 0.0f, CLayout::BUTTON_Y));
	EXPECT_LT(HitTestButton(Test.m_Input, 0.0f, CLayout::BUTTON_Y), 0);
	EXPECT_LT(std::sqrt(CLayout::SPECTATOR_LEAVE_X * CLayout::SPECTATOR_LEAVE_X +
				   CLayout::SPECTATOR_LEAVE_Y * CLayout::SPECTATOR_LEAVE_Y),
		360.0f);
}

// The watchers stand on an outer arc around the table, not in two straight
// columns. The arc has to be genuinely further out than the old columns were
// (353 units at the closest), has to read as one ring with mirror symmetry, and
// has to stay clear of everything the table draws near its edges.
TEST(DouDizhuPresentation, SpectatorPositionsFollowOuterArc)
{
	constexpr float DEG_TO_RAD = 3.14159265358979323846f / 180.0f;
	constexpr float CLOSEST_OLD_COLUMN = 353.0f;
	const float aAngle[CVisualId::SPECTATOR_POSITIONS] = {4.0f, 21.0f, 38.0f, 38.0f, 21.0f, 4.0f, 0.0f};

	float aX[CVisualId::SPECTATOR_POSITIONS] = {};
	float aY[CVisualId::SPECTATOR_POSITIONS] = {};
	for(int Index = 0; Index < CVisualId::SPECTATOR_POSITIONS; Index++)
	{
		CLayout::SpectatorOffset(Index, &aX[Index], &aY[Index]);
		EXPECT_FLOAT_EQ(CLayout::SpectatorArcAngle(Index), aAngle[Index]) << "position " << Index;

		// The position is the point of the ellipse at that angle, on the side the
		// slot belongs to. Expressing the check as the formula rather than as a
		// literal keeps the geometry and the test from drifting apart.
		const bool Right = Index >= 3;
		const float Radians = aAngle[Index] * DEG_TO_RAD;
		const float ExpectedX = (Right ? 1.0f : -1.0f) * CLayout::SPECTATOR_ARC_RX * std::cos(Radians);
		const float ExpectedY = CLayout::SPECTATOR_ARC_CENTER_Y - CLayout::SPECTATOR_ARC_RY * std::sin(Radians);
		EXPECT_NEAR(aX[Index], ExpectedX, 0.05f) << "position " << Index;
		EXPECT_NEAR(aY[Index], ExpectedY, 0.05f) << "position " << Index;
	}

	// Left half, right half, and an exact mirror across the axis.
	for(int Index = 0; Index < 3; Index++)
		EXPECT_LT(aX[Index], 0.0f) << "left arc, position " << Index;
	for(int Index = 3; Index < 6; Index++)
		EXPECT_GT(aX[Index], 0.0f) << "right arc, position " << Index;
	EXPECT_FLOAT_EQ(aX[6], CLayout::SPECTATOR_ARC_RX) << "the reserved slot closes the arc on the axis";
	for(int Index = 0; Index < 3; Index++)
	{
		EXPECT_NEAR(aX[Index], -aX[5 - Index], 0.05f) << "mirror of position " << Index;
		EXPECT_NEAR(aY[Index], aY[5 - Index], 0.05f) << "mirror of position " << Index;
	}

	// One ring, not three islands: neighbours on the same side are close enough
	// to read as an arc and far enough apart that their bodies never touch.
	const int aPairs[][2] = {{0, 1}, {1, 2}, {3, 4}, {4, 5}};
	for(const auto &Pair : aPairs)
	{
		const float Distance = std::sqrt(
			(aX[Pair[0]] - aX[Pair[1]]) * (aX[Pair[0]] - aX[Pair[1]]) +
			(aY[Pair[0]] - aY[Pair[1]]) * (aY[Pair[0]] - aY[Pair[1]]));
		EXPECT_GE(Distance, CLayout::SPECTATOR_MIN_GAP) << "positions " << Pair[0] << " and " << Pair[1];
		EXPECT_LE(Distance, CLayout::SPECTATOR_MAX_GAP) << "positions " << Pair[0] << " and " << Pair[1];
	}

	// Every real slot is further from the table than the old columns were, and
	// further than the wood of the table (360 units), which is the whole point of
	// the change. A watcher is display only and is never hit tested, so the 360
	// unit aiming radius does not apply to it.
	for(int Index = 0; Index < 6; Index++)
	{
		const float Distance = std::sqrt(aX[Index] * aX[Index] +
						 (aY[Index] - CLayout::TABLE_CENTER_Y) * (aY[Index] - CLayout::TABLE_CENTER_Y));
		EXPECT_GT(Distance, CLayout::SPECTATOR_MIN_RADIUS) << "position " << Index;
		EXPECT_GT(Distance, CLOSEST_OLD_COLUMN) << "the arc must be further out than the old columns, position " << Index;
	}

	// Clear of what the table draws at its edges: a full opponent fan reaches
	// |x| = 320 (a 140 unit half fan on a seat at 180), the identity plates sit
	// at |x| = 290, and the played card row is the band around y = -100. The
	// played row is a horizontal band of 64 unit tall cards around y = -100 that
	// reaches |x| <= 323, so a slot is clear of it either by being outside that
	// band or by sitting beyond its extent.
	constexpr float PLAYED_ROW_HALF_HEIGHT = 32.0f;
	constexpr float PLAYED_ROW_HALF_WIDTH = 323.0f;
	for(int Index = 0; Index < 6; Index++)
	{
		EXPECT_GT(std::fabs(aX[Index]), 320.0f) << "clear of the backs and the identity plates, position " << Index;
		const bool AboveOrBelowRow = aY[Index] <= CLayout::TABLE_CENTER_Y - PLAYED_ROW_HALF_HEIGHT ||
					     aY[Index] >= CLayout::TABLE_CENTER_Y + PLAYED_ROW_HALF_HEIGHT;
		const bool BeyondRow = std::fabs(aX[Index]) > PLAYED_ROW_HALF_WIDTH;
		EXPECT_TRUE(AboveOrBelowRow || BeyondRow) << "clear of the played card row, position " << Index;
	}

	// Only six objects are ever projected; the seventh position is reserved.
	EXPECT_EQ(CVisualId::SPECTATOR_SLOTS, CVisualId::SPECTATOR_OVERFLOW + 1);
	EXPECT_GT(CVisualId::SPECTATOR_POSITIONS, CVisualId::SPECTATOR_SLOTS);
	// Out of range reads as the origin instead of a stale coordinate, and has no
	// angle to report either.
	float X = 99.0f, Y = 99.0f;
	CLayout::SpectatorOffset(-1, &X, &Y);
	EXPECT_FLOAT_EQ(X, 0.0f);
	EXPECT_FLOAT_EQ(Y, 0.0f);
	CLayout::SpectatorOffset(CVisualId::SPECTATOR_POSITIONS, &X, &Y);
	EXPECT_FLOAT_EQ(X, 0.0f);
	EXPECT_FLOAT_EQ(Y, 0.0f);
	EXPECT_FLOAT_EQ(CLayout::SpectatorArcAngle(-1), 0.0f);
	EXPECT_FLOAT_EQ(CLayout::SpectatorArcAngle(CVisualId::SPECTATOR_POSITIONS), 0.0f);
}

// The watcher list is public information of the spectator view: the five lowest
// client ids are listed in one order for every watcher, and the sixth position
// is a plain indicator that must not carry the identity of anybody.
TEST(DouDizhuPresentation, SpectatorListShowsFiveAndOneOverflow)
{
	const CTableSession Session;
	const int aCounts[] = {0, 1, 3, 5, 6, 7};
	for(const int Count : aCounts)
	{
		CTestInput Test = MakeSpectatorInput(Count);
		FillSpectator(Test, Count);
		const CProjection Projection = BuildProjection(Session, -1, Test.m_Input);
		const std::vector<const CVisualTee *> Watchers = SpectatorTees(Projection);

		const int Listed = std::min(Count, CVisualId::SPECTATORS_SHOWN);
		const int Expected = Listed + (Count > CVisualId::SPECTATORS_SHOWN ? 1 : 0);
		EXPECT_EQ(static_cast<int>(Watchers.size()), Expected) << "watchers=" << Count;

		std::set<int> Ids;
		for(int Index = 0; Index < Listed; Index++)
		{
			const CVisualTee *pTee = Watchers[Index];
			ASSERT_NE(pTee, nullptr);
			EXPECT_EQ(pTee->m_CardIndex, Index) << "watchers=" << Count;
			EXPECT_EQ(pTee->m_Slot, CVisualId::Spectator(Index));
			EXPECT_EQ(pTee->m_Seat, -1);
			EXPECT_EQ(pTee->m_RelativeSeat, -1);
			EXPECT_EQ(pTee->m_Score, (Index + 1) * 100) << "the list shows beans, not a position";
			EXPECT_TRUE(pTee->m_Id >= 0 && pTee->m_Id < MAX_CLIENTS);
			EXPECT_TRUE(Ids.insert(pTee->m_Id).second) << "duplicate id " << pTee->m_Id;
			char aName[MAX_NAME_LENGTH];
			str_format(aName, sizeof(aName), "watcher%d", Index);
			EXPECT_STREQ(pTee->m_aName, aName);
			char aSkin[MAX_SKIN_LENGTH];
			str_format(aSkin, sizeof(aSkin), "skin%d", Index);
			EXPECT_STREQ(pTee->m_aSkin, aSkin);
			EXPECT_EQ(pTee->m_Direction, (Index % 2 == 0) ? 1 : -1);
			EXPECT_EQ(pTee->m_Jumped, Index == 2 ? 3 : 0);
			EXPECT_EQ(pTee->m_Weapon, -1);
			EXPECT_EQ(pTee->m_AttackTick, 0);
			float X = 0.0f, Y = 0.0f;
			CLayout::SpectatorOffset(Index, &X, &Y);
			EXPECT_FLOAT_EQ(pTee->m_X, X) << "watchers=" << Count << " index=" << Index;
			EXPECT_FLOAT_EQ(pTee->m_Y, Y) << "watchers=" << Count << " index=" << Index;
		}

		bool HasIndicator = false;
		for(size_t Position = static_cast<size_t>(Listed); Position < Watchers.size(); Position++)
		{
			const CVisualTee *pTee = Watchers[Position];
			ASSERT_NE(pTee, nullptr);
			HasIndicator = true;
			EXPECT_EQ(Count > CVisualId::SPECTATORS_SHOWN, true);
			EXPECT_EQ(pTee->m_CardIndex, CVisualId::SPECTATOR_OVERFLOW);
			EXPECT_EQ(pTee->m_Slot, CVisualId::Spectator(CVisualId::SPECTATOR_OVERFLOW));
			EXPECT_STREQ(pTee->m_aName, "More than 5");
			EXPECT_STREQ(pTee->m_aSkin, "default");
			EXPECT_EQ(pTee->m_Country, -1);
			EXPECT_EQ(pTee->m_UseCustomColor, 0);
			EXPECT_EQ(pTee->m_Weapon, -1);
			EXPECT_EQ(pTee->m_Emote, EMOTE_NORMAL);
			EXPECT_EQ(pTee->m_Direction, 0);
			EXPECT_EQ(pTee->m_Jumped, 0);
			EXPECT_EQ(pTee->m_AttackTick, 0);
			// The indicator sits on the last real arc slot, not on a literal
			// coordinate: the arc may be adjusted and this stays correct.
			float OverflowX = 0.0f, OverflowY = 0.0f;
			CLayout::SpectatorOffset(CVisualId::SPECTATOR_OVERFLOW, &OverflowX, &OverflowY);
			EXPECT_FLOAT_EQ(pTee->m_X, OverflowX);
			EXPECT_FLOAT_EQ(pTee->m_Y, OverflowY);
			EXPECT_TRUE(pTee->m_Id >= 0 && pTee->m_Id < MAX_CLIENTS);
			EXPECT_TRUE(Ids.insert(pTee->m_Id).second) << "duplicate id " << pTee->m_Id;
			// The indicator stands for nobody: no watcher beyond the fifth may
			// leak a name or a skin into it.
		}
		EXPECT_EQ(HasIndicator, Count > CVisualId::SPECTATORS_SHOWN) << "watchers=" << Count;

		// A spectator view never carries a private card, a seat label or the
		// table's own LEAVE: its whole point is the public table.
		int CardFaces = 0;
		int TableLeaves = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role == EVisualRole::CARD_FACE)
				CardFaces++;
			if(Tee.m_Slot == CVisualId::TableLeave())
				TableLeaves++;
		}
		EXPECT_EQ(CardFaces, 0) << "watchers=" << Count;
		EXPECT_EQ(TableLeaves, 0) << "watchers=" << Count;
	}
}

// The projected watcher copies the pose of the real one, so a jump, a direction,
// an eye emote and a facing are visible without letting any of them drive a real
// character. The aim direction is the one field that is not copied: it is rebuilt
// per viewer from the seat the watcher watches. Weapon and attack animation are
// filtered out even when the input still carries values from the lobby.
TEST(DouDizhuPresentation, SpectatorPoseIsCopiedWithoutWeapons)
{
	CTestInput Test = MakeSpectatorInput(1);
	CSpectatorVisual &Visual = Test.m_Input.m_aSpectators[0];
	Visual.m_ClientId = 42;
	Visual.m_Identity.m_Valid = true;
	str_copy(Visual.m_Identity.m_aName, "poser", sizeof(Visual.m_Identity.m_aName));
	str_copy(Visual.m_Identity.m_aSkin, "bluekitty", sizeof(Visual.m_Identity.m_aSkin));
	Visual.m_Identity.m_Country = 276;
	Visual.m_Identity.m_UseCustomColor = 1;
	Visual.m_Identity.m_ColorBody = 0x112233;
	Visual.m_Identity.m_ColorFeet = 0x445566;
	// The watcher watches seat 1. That decision is what the direction is rebuilt
	// from, so the cursor vector itself is not what a viewer sees.
	Visual.m_LookSeat = 1;
	Visual.m_Direction = -1;
	Visual.m_Jumped = 3;
	Visual.m_Weapon = WEAPON_GUN;
	Visual.m_Emote = EMOTE_ANGRY;
	Visual.m_AttackTick = 17;

	const CProjection Projection = BuildProjection(CTableSession(), -1, Test.m_Input);
	const std::vector<const CVisualTee *> Watchers = SpectatorTees(Projection);
	ASSERT_EQ(Watchers.size(), 1u);
	const CVisualTee *pTee = Watchers[0];
	EXPECT_EQ(pTee->m_Role, EVisualRole::SPECTATOR_AVATAR);
	EXPECT_EQ(pTee->m_Slot, CVisualId::Spectator(0));
	EXPECT_EQ(pTee->m_Direction, -1);
	EXPECT_EQ(pTee->m_Jumped, 3);
	EXPECT_EQ(pTee->m_Weapon, -1);
	EXPECT_EQ(pTee->m_Emote, EMOTE_ANGRY);
	EXPECT_EQ(pTee->m_AttackTick, 0);
	// The eyes point from the watcher's own arc slot at where the watched seat
	// stands in this view. The spectator frame has no seats of its own, so the
	// watched seat keeps its authoritative index there.
	float FromX = 0.0f, FromY = 0.0f, ToX = 0.0f, ToY = 0.0f;
	CLayout::SpectatorOffset(0, &FromX, &FromY);
	CLayout::SeatOffset(RelativeSeat(1, -1, 3), &ToX, &ToY);
	const float Len = std::sqrt((ToX - FromX) * (ToX - FromX) + (ToY - FromY) * (ToY - FromY));
	EXPECT_NEAR(pTee->m_TargetX, (ToX - FromX) / Len, 1e-4f);
	EXPECT_NEAR(pTee->m_TargetY, (ToY - FromY) / Len, 1e-4f);
	EXPECT_STREQ(pTee->m_aName, "poser");
	EXPECT_STREQ(pTee->m_aSkin, "bluekitty");
	EXPECT_EQ(pTee->m_Country, 276);
	EXPECT_EQ(pTee->m_UseCustomColor, 1);
	EXPECT_EQ(pTee->m_ColorBody, 0x112233);
	EXPECT_EQ(pTee->m_ColorFeet, 0x445566);

	// A watcher without a readable identity is still drawn with the neutral skin,
	// but carries no name plate. The inventory of objects stays the same.
	Test.m_Input.m_aSpectators[0].m_Identity.m_Valid = false;
	Test.m_Input.m_aSpectators[0].m_Identity.m_aName[0] = '\0';
	Test.m_Input.m_aSpectators[0].m_Identity.m_aSkin[0] = '\0';
	const CProjection Anonymous = BuildProjection(CTableSession(), -1, Test.m_Input);
	ASSERT_EQ(SpectatorTees(Anonymous).size(), 1u);
	EXPECT_STREQ(SpectatorTees(Anonymous)[0]->m_aSkin, "default");
	EXPECT_STREQ(SpectatorTees(Anonymous)[0]->m_aName, "");

	// A seated viewer sees the watcher row too, so a player at the table can tell
	// who is watching. The lobby and the resource room still do not: they show a
	// thumbnail and a manifest, not the table.
	CTestInput Seated;
	Seated.m_Input.m_SpectatorCount = 1;
	Visual.m_Identity.m_Valid = true;
	str_copy(Visual.m_Identity.m_aName, "poser", sizeof(Visual.m_Identity.m_aName));
	str_copy(Visual.m_Identity.m_aSkin, "bluekitty", sizeof(Visual.m_Identity.m_aSkin));
	Seated.m_Input.m_aSpectators[0] = Visual;
	// "Watches seat 1" is a rotation, so every viewer has to read the gaze as
	// landing on its own picture of that seat: viewer 0 keeps relative seat 1,
	// viewer 1 gets relative seat 0 (the watcher is looking at the viewer) and
	// viewer 2 gets relative seat 2. The avatar itself stays on the same arc slot
	// in all four views.
	for(int Viewer = 0; Viewer < 3; Viewer++)
	{
		const CProjection SeatedProjection = BuildProjection(CTableSession(), Viewer, Seated.m_Input);
		const std::vector<const CVisualTee *> SeatedWatchers = SpectatorTees(SeatedProjection);
		ASSERT_EQ(SeatedWatchers.size(), 1u) << "viewer " << Viewer;
		EXPECT_FLOAT_EQ(SeatedWatchers[0]->m_X, FromX) << "viewer " << Viewer;
		EXPECT_FLOAT_EQ(SeatedWatchers[0]->m_Y, FromY) << "viewer " << Viewer;
		EXPECT_STREQ(SeatedWatchers[0]->m_aName, "poser") << "viewer " << Viewer;
		EXPECT_EQ(SeatedWatchers[0]->m_Seat, -1) << "a watcher owns no seat";
		EXPECT_EQ(SeatedWatchers[0]->m_RelativeSeat, -1) << "a watcher owns no relative seat";
		EXPECT_EQ(SeatedWatchers[0]->m_Weapon, -1) << "viewer " << Viewer;
		EXPECT_EQ(SeatedWatchers[0]->m_AttackTick, 0) << "viewer " << Viewer;
		float SeatX = 0.0f, SeatY = 0.0f;
		CLayout::SeatOffset(RelativeSeat(1, Viewer, 3), &SeatX, &SeatY);
		const float SeatLen = std::sqrt((SeatX - FromX) * (SeatX - FromX) + (SeatY - FromY) * (SeatY - FromY));
		EXPECT_NEAR(SeatedWatchers[0]->m_TargetX, (SeatX - FromX) / SeatLen, 1e-4f) << "viewer " << Viewer;
		EXPECT_NEAR(SeatedWatchers[0]->m_TargetY, (SeatY - FromY) / SeatLen, 1e-4f) << "viewer " << Viewer;
	}
	EXPECT_EQ(SpectatorTees(BuildLobbyProjection(Seated.m_Input)).size(), 0u);
	EXPECT_EQ(SpectatorTees(BuildResourceProjection(Seated.m_Input)).size(), 0u);
}

// Six watchers do not fit the five arc positions, so every table view has to
// agree on the same five identities plus the neutral overflow indicator. The
// indicator stands for nobody: default skin, no seat, neutral pose, no name of
// the hidden watcher.
TEST(DouDizhuPresentation, SpectatorOverflowIsIdenticalInEveryTableView)
{
	CTestInput Test = MakeSpectatorInput(CVisualId::SPECTATORS_SHOWN + 1);
	FillSpectator(Test, CVisualId::SPECTATORS_SHOWN + 1);
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		Test.m_Input.m_aSpectators[Index].m_LookSeat = Index % 3;

	CProjection FirstProjection;
	std::vector<const CVisualTee *> Reference;
	for(int Viewer = -1; Viewer < 3; Viewer++)
	{
		const CProjection Projection = BuildProjection(CTableSession(), Viewer, Test.m_Input);
		const std::vector<const CVisualTee *> Watchers = SpectatorTees(Projection);
		ASSERT_EQ(Watchers.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN + 1)) << "viewer " << Viewer;
		if(Reference.empty())
		{
			FirstProjection = Projection;
			Reference = SpectatorTees(FirstProjection);
			continue;
		}
		for(size_t Index = 0; Index < Watchers.size(); Index++)
		{
			EXPECT_EQ(Watchers[Index]->m_Slot, Reference[Index]->m_Slot) << "viewer " << Viewer;
			EXPECT_EQ(Watchers[Index]->m_CardIndex, Reference[Index]->m_CardIndex) << "viewer " << Viewer;
			EXPECT_FLOAT_EQ(Watchers[Index]->m_X, Reference[Index]->m_X) << "viewer " << Viewer;
			EXPECT_FLOAT_EQ(Watchers[Index]->m_Y, Reference[Index]->m_Y) << "viewer " << Viewer;
			EXPECT_STREQ(Watchers[Index]->m_aName, Reference[Index]->m_aName) << "viewer " << Viewer;
			EXPECT_STREQ(Watchers[Index]->m_aSkin, Reference[Index]->m_aSkin) << "viewer " << Viewer;
		}
	}
	ASSERT_EQ(Reference.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN + 1));

	// The five real watchers keep their identity, in arc order.
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		EXPECT_EQ(Reference[Index]->m_CardIndex, Index);
		EXPECT_EQ(Reference[Index]->m_Seat, -1);
		char aExpected[32];
		str_format(aExpected, sizeof(aExpected), "watcher%d", Index);
		EXPECT_STREQ(Reference[Index]->m_aName, aExpected);
	}

	// The sixth object is the overflow indicator and nothing of the hidden
	// watcher may reach it.
	const CVisualTee *pOverflow = Reference[CVisualId::SPECTATORS_SHOWN];
	EXPECT_EQ(pOverflow->m_CardIndex, CVisualId::SPECTATOR_OVERFLOW);
	EXPECT_EQ(pOverflow->m_Seat, -1);
	EXPECT_EQ(pOverflow->m_RelativeSeat, -1);
	EXPECT_STREQ(pOverflow->m_aName, "More than 5");
	EXPECT_STREQ(pOverflow->m_aSkin, "default");
	EXPECT_EQ(pOverflow->m_Direction, 0);
	EXPECT_EQ(pOverflow->m_Jumped, 0);
	EXPECT_EQ(pOverflow->m_Emote, EMOTE_NORMAL);
	EXPECT_EQ(pOverflow->m_AttackTick, 0);
	EXPECT_EQ(pOverflow->m_Weapon, -1);
}

// The decision which seat a watcher watches is taken at the table anchor, which
// is where the watcher's own tee stands. Two opponent seats are more than sixty
// degrees apart there, so a cursor aimed at one names it, while a cursor aimed
// between them or behind the table names nobody.
TEST(DouDizhuPresentation, SpectatorLookSeatIsResolvedAtTheTableAnchor)
{
	for(int Seat = 1; Seat < 3; Seat++)
	{
		float SeatX = 0.0f, SeatY = 0.0f;
		CLayout::SeatOffset(Seat, &SeatX, &SeatY);
		EXPECT_EQ(ResolveSpectatorLookSeat(SeatX, SeatY, 3), Seat) << "seat " << Seat;
		// Only the angle matters, not how far the cursor is pushed out.
		EXPECT_EQ(ResolveSpectatorLookSeat(SeatX * 3.0f, SeatY * 3.0f, 3), Seat) << "seat " << Seat;
	}
	// Relative seat 0 is the anchor itself: a cursor cannot point at its own tee,
	// so the origin names no seat.
	EXPECT_EQ(ResolveSpectatorLookSeat(0.0f, 0.0f, 3), -1);
	// Straight up runs exactly between the two opponents, so the margin rule
	// rejects it instead of picking one of them.
	EXPECT_EQ(ResolveSpectatorLookSeat(0.0f, -1.0f, 3), -1);
	// Behind the table is no seat either.
	EXPECT_EQ(ResolveSpectatorLookSeat(0.0f, 1.0f, 3), -1);
	EXPECT_EQ(ResolveSpectatorLookSeat(1.0f, 0.0f, 3), -1);
	// No seats, no decision.
	EXPECT_EQ(ResolveSpectatorLookSeat(1.0f, -2.0f, 0), -1);
}

// The drawn gaze leaves the avatar's own arc slot and lands on the seat as this
// viewer sees it, so "watches A" survives the rotation of every seat view.
TEST(DouDizhuPresentation, SpectatorLookDirectionIsARotation)
{
	for(int Slot = 0; Slot < CVisualId::SPECTATOR_POSITIONS; Slot++)
	{
		float FromX = 0.0f, FromY = 0.0f;
		CLayout::SpectatorOffset(Slot, &FromX, &FromY);
		for(int LookSeat = 0; LookSeat < 3; LookSeat++)
		{
			for(int Viewer = -1; Viewer < 3; Viewer++)
			{
				float TargetX = 0.0f, TargetY = 0.0f;
				SpectatorLookDirection(Slot, LookSeat, Viewer, 3, &TargetX, &TargetY);
				float ToX = 0.0f, ToY = 0.0f;
				CLayout::SeatOffset(RelativeSeat(LookSeat, Viewer, 3), &ToX, &ToY);
				const float Length = std::sqrt((ToX - FromX) * (ToX - FromX) + (ToY - FromY) * (ToY - FromY));
				ASSERT_GT(Length, 0.001f);
				EXPECT_NEAR(TargetX, (ToX - FromX) / Length, 1e-4f)
					<< "slot " << Slot << " look " << LookSeat << " viewer " << Viewer;
				EXPECT_NEAR(TargetY, (ToY - FromY) / Length, 1e-4f)
					<< "slot " << Slot << " look " << LookSeat << " viewer " << Viewer;
				// The unit vector has to point at the seat, not away from it.
				EXPECT_GT(TargetX * (ToX - FromX) + TargetY * (ToY - FromY), 0.0f)
					<< "slot " << Slot << " look " << LookSeat << " viewer " << Viewer;
			}
		}
	}
	// No named seat: the eyes rest in the neutral downward direction instead of
	// staring at a seat nobody watches.
	float TargetX = 5.0f, TargetY = 5.0f;
	SpectatorLookDirection(0, -1, 0, 3, &TargetX, &TargetY);
	EXPECT_FLOAT_EQ(TargetX, 0.0f);
	EXPECT_FLOAT_EQ(TargetY, 1.0f);
	SpectatorLookDirection(0, 1, 0, 0, &TargetX, &TargetY);
	EXPECT_FLOAT_EQ(TargetX, 0.0f);
	EXPECT_FLOAT_EQ(TargetY, 1.0f);
}

// A watcher is display only: it owns no seat and no card, so it must not change
// a single hand or button hit, whatever slot it stands on.
TEST(DouDizhuPresentation, SpectatorsDoNotChangeHitTesting)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int HandSize = static_cast<int>(Session.Seat(0).m_Hand.size());

	CTestInput Plain;
	Plain.SyncWithSession(Session);

	CTestInput Watched;
	Watched.SyncWithSession(Session);
	Watched.m_Input.m_SpectatorCount = CVisualId::SPECTATORS_SHOWN + 1;
	FillSpectator(Watched, CVisualId::SPECTATORS_SHOWN + 1);

	// Every card and every button, plus the arc slots themselves: no watcher may
	// turn one of them into a hit or take one away.
	std::vector<std::pair<float, float>> Targets;
	for(int Index = 0; Index < 6; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::HandCardOffset(Index, false, &X, &Y);
		Targets.emplace_back(X, Y);
	}
	for(int Button = 0; Button < 4; Button++)
	{
		Watched.m_Input.m_aButtons[Button] = true;
		Plain.m_Input.m_aButtons[Button] = true;
		float X = 0.0f, Y = 0.0f;
		CLayout::ButtonOffset(Button, &X, &Y);
		Targets.emplace_back(X, Y);
	}
	for(int Slot = 0; Slot < CVisualId::SPECTATOR_POSITIONS; Slot++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::SpectatorOffset(Slot, &X, &Y);
		Targets.emplace_back(X, Y);
	}
	for(const std::pair<float, float> &Target : Targets)
	{
		EXPECT_EQ(HitTestHandCard(Watched.m_Input, HandSize, Target.first, Target.second),
			HitTestHandCard(Plain.m_Input, HandSize, Target.first, Target.second))
			<< "at " << Target.first << "," << Target.second;
		EXPECT_EQ(HitTestButton(Watched.m_Input, Target.first, Target.second),
			HitTestButton(Plain.m_Input, Target.first, Target.second))
			<< "at " << Target.first << "," << Target.second;
	}

	// And every projected watcher carries no seat a click could address.
	const CProjection Projection = BuildProjection(Session, 0, Watched.m_Input);
	const std::vector<const CVisualTee *> Watchers = SpectatorTees(Projection);
	ASSERT_EQ(Watchers.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN + 1));
	for(const CVisualTee *pTee : Watchers)
	{
		EXPECT_EQ(pTee->m_Seat, -1);
		EXPECT_EQ(pTee->m_RelativeSeat, -1);
	}
	EXPECT_EQ(CountRole(Projection, EVisualRole::AVATAR), 3);
	// The viewer's own hand is the only card face: a watcher adds no card, and
	// the projection of the hand stays exactly the one without watchers.
	const CProjection PlainProjection = BuildProjection(Session, 0, Plain.m_Input);
	EXPECT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), CountRole(PlainProjection, EVisualRole::CARD_FACE));
	EXPECT_EQ(CountRole(Projection, EVisualRole::CARD_FACE), HandCardIndices(Projection).size());
}

// A seat the server plays is named by the server, both at the table and in the
// lobby thumbnail. The identity has to cover the three real seats and nothing
// else: the fourth seat of the array is storage, not a seat of the game.
TEST(DouDizhuPresentation, ServerDrivenIdentityNamesAllSeats)
{
	const char *const s_apExpected[] = {"AI 新手", "AI 新手", "AI 新手"};
	for(int Seat = 0; Seat < 3; Seat++)
	{
		const CVisualIdentity Identity = ServerDrivenIdentity(Seat);
		EXPECT_TRUE(Identity.m_Valid) << "seat " << Seat;
		EXPECT_STREQ(Identity.m_aName, s_apExpected[Seat]);
		EXPECT_STREQ(Identity.m_aSkin, "default");
		EXPECT_EQ(Identity.m_Country, -1);
		EXPECT_EQ(Identity.m_UseCustomColor, 0);
	}
	EXPECT_STREQ(ServerDrivenIdentity(0, EBotLevel::ADVANCED).m_aName, "AI 高手");
	EXPECT_STREQ(ServerDrivenIdentity(1, EBotLevel::EXPERT).m_aName, "AI 老千");
	EXPECT_FALSE(ServerDrivenIdentity(-1).m_Valid);
	EXPECT_FALSE(ServerDrivenIdentity(3).m_Valid);
	const CVisualIdentity Invalid = ServerDrivenIdentity(MAX_SEATS);
	EXPECT_FALSE(Invalid.m_Valid);
	EXPECT_STREQ(Invalid.m_aName, "");
}

// The resource manifest is the contract between the asset generator and the
// resource room: every name in it has to exist as a skin, and every card face
// has to be spelled the way FormatSkinName spells it. Comparing against
// FormatSkinName instead of re-listing the 52 names keeps the two in step.
TEST(DouDizhuPresentation, ResourceManifestCoversEveryTableSkin)
{
	EXPECT_EQ(RESOURCE_SKIN_COUNT, 109);
	std::set<std::string> Seen;
	for(int Index = 0; Index < RESOURCE_SKIN_COUNT; Index++)
	{
		const char *pName = ResourceSkinName(Index);
		ASSERT_NE(pName, nullptr) << Index;
		ASSERT_NE(pName[0], '\0') << Index;
		EXPECT_EQ(str_comp_nocase_num(pName, "ddz1_", 5), 0) << pName;
		EXPECT_LT(str_length(pName), MAX_SKIN_LENGTH) << pName;
		EXPECT_TRUE(Seen.insert(pName).second) << "duplicate resource " << pName;
		EXPECT_EQ(ResourceSkinIndex(pName), Index) << pName;
	}

	// Every card of the deck resolves to a card face entry.
	for(const CCard &Card : StandardDeck())
	{
		char aSkin[MAX_SKIN_LENGTH];
		FormatSkinName(Card, aSkin, sizeof(aSkin));
		const int Index = ResourceSkinIndex(aSkin);
		ASSERT_GE(Index, 0) << aSkin;
		EXPECT_LT(Index, RESOURCE_CARD_FACES) << aSkin;
	}

	EXPECT_EQ(Seen.count("ddz1_jb"), 1u);
	EXPECT_EQ(Seen.count("ddz1_jr"), 1u);
	EXPECT_EQ(Seen.count("ddz1_back"), 1u);
	EXPECT_EQ(Seen.count("ddz1_transparent"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_load"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_join"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_spectate"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_leave"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_ai"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_human"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_load"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_join"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_spectate"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_leave"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_ai"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_human"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_verify"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_confirm"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_zh_hint"), 1u);

	// The named indices are the grouping the projection and the tests rely on:
	// the card faces, the back, the transparent label skin, the empty frame and
	// then the labelled buttons.
	EXPECT_EQ(ResourceSkinIndex("ddz1_back"), RESOURCE_BACK_INDEX);
	EXPECT_EQ(ResourceSkinIndex("ddz1_transparent"), RESOURCE_TRANSPARENT_INDEX);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button"), RESOURCE_EMPTY_BUTTON_INDEX);
	EXPECT_EQ(ResourceSkinIndex("ddz1_item_egg"), RESOURCE_ITEM_EGG_INDEX);
	EXPECT_EQ(ResourceSkinIndex("ddz1_item_tomato"), RESOURCE_ITEM_TOMATO_INDEX);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_ready"), RESOURCE_FIRST_LABELLED_BUTTON);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_ready"), RESOURCE_FIRST_ZH_LABELLED_BUTTON);
	EXPECT_EQ(RESOURCE_TRANSPARENT_INDEX, RESOURCE_BACK_INDEX + 1);
	EXPECT_EQ(RESOURCE_EMPTY_BUTTON_INDEX, RESOURCE_TRANSPARENT_INDEX + 1);

	// Out of range indices are rejected instead of reading past the table.
	EXPECT_STREQ(ResourceSkinName(-1), "");
	EXPECT_STREQ(ResourceSkinName(RESOURCE_SKIN_COUNT), "");
	EXPECT_EQ(ResourceSkinIndex(""), -1);
	EXPECT_EQ(ResourceSkinIndex(nullptr), -1);
	EXPECT_EQ(ResourceSkinIndex("ddz1_not_a_skin"), -1);

	// Each viewer loads only its language's 80-entry list: the 57 shared skins
	// followed by the 23 labelled buttons of that language.
	EXPECT_EQ(RESOURCE_LANGUAGE_SKIN_COUNT, 84);
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		const std::string Prefix = Language == ELanguage::ZH ? "ddz1_button_zh_" : "ddz1_button_";
		for(int Index = 0; Index < RESOURCE_LANGUAGE_SKIN_COUNT; Index++)
		{
			const char *pName = ResourceSkinNameForLanguage(Language, Index);
			ASSERT_NE(pName, nullptr) << Index;
			ASSERT_NE(pName[0], '\0') << Index;
			if(Index < RESOURCE_FIRST_LABELLED_BUTTON)
				EXPECT_STREQ(pName, ResourceSkinName(Index));
			else
				EXPECT_NE(str_startswith(pName, Prefix.c_str()), nullptr) << Index;
			if(Language == ELanguage::EN)
				EXPECT_EQ(str_startswith(pName, "ddz1_button_zh_"), nullptr) << "English viewer must not see Chinese buttons";
			else if(Index >= RESOURCE_FIRST_LABELLED_BUTTON)
				EXPECT_NE(str_comp(pName, ResourceSkinName(Index)), 0) << "Chinese viewer must not see English buttons";
		}
		EXPECT_STREQ(ResourceSkinNameForLanguage(Language, -1), "");
		EXPECT_STREQ(ResourceSkinNameForLanguage(Language, RESOURCE_LANGUAGE_SKIN_COUNT), "");
	}
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::EN, RESOURCE_FIRST_LABELLED_BUTTON), "ddz1_button_ready");
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::ZH, RESOURCE_FIRST_LABELLED_BUTTON), "ddz1_button_zh_ready");
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::EN, RESOURCE_LANGUAGE_SKIN_COUNT - 1), "ddz1_button_resume");
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::ZH, RESOURCE_LANGUAGE_SKIN_COUNT - 1), "ddz1_button_zh_resume");
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::EN, RESOURCE_ITEM_EGG_INDEX), "ddz1_item_egg");
	EXPECT_STREQ(ResourceSkinNameForLanguage(ELanguage::ZH, RESOURCE_ITEM_TOMATO_INDEX), "ddz1_item_tomato");
}

// The labelled buttons sit in one block at the tail of the manifest, and the
// label of an entry is readable through the same index the grid uses.
TEST(DouDizhuPresentation, ResourceButtonsCarryTheirLabels)
{
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON), "ready");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON + RESOURCE_LABELLED_BUTTONS - 1), "resume");
	// The room flow tail, in manifest order: LOAD, SPECTATE, LEAVE, VERIFY, CONFIRM, HINT.
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_load"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 8);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_spectate"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 7);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_leave"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 6);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_verify"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 5);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_confirm"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 4);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_hint"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 3);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_auto"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 2);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_resume"), RESOURCE_FIRST_ZH_LABELLED_BUTTON - 1);
	// The Chinese block mirrors the English label list in the same order.
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_ZH_LABELLED_BUTTON), "ready");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_SKIN_COUNT - 1), "resume");
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_load"), RESOURCE_SKIN_COUNT - 8);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_spectate"), RESOURCE_SKIN_COUNT - 7);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_leave"), RESOURCE_SKIN_COUNT - 6);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_verify"), RESOURCE_SKIN_COUNT - 5);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_confirm"), RESOURCE_SKIN_COUNT - 4);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_hint"), RESOURCE_SKIN_COUNT - 3);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_auto"), RESOURCE_SKIN_COUNT - 2);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_zh_resume"), RESOURCE_SKIN_COUNT - 1);
	// Card faces, the back, the transparent skin and the empty frame carry no label.
	EXPECT_STREQ(ResourceButtonLabel(0), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_BACK_INDEX), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_TRANSPARENT_INDEX), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_EMPTY_BUTTON_INDEX), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON - 1), "");
}

// The resource room borrows table slots because a dedicated segment would push
// COUNT past MAX_CLIENTS. Its single button is snapped in the same frame as the
// entries, so it must not be borrowed by any entry, and the chat stand-in slots
// stay free as well: a system whisper is queued in every flow, and a skin on the
// id its author identity is written to would print the line under a skin name.
TEST(DouDizhuPresentation, ResourceSlotsAreUniqueAndLeaveTheRoomButtonFree)
{
	std::set<int> Slots;
	for(int Index = 0; Index < RESOURCE_LANGUAGE_SKIN_COUNT; Index++)
	{
		const int Slot = CVisualId::ResourceSlot(Index);
		ASSERT_GE(Slot, 0) << Index;
		ASSERT_LT(Slot, CVisualId::COUNT) << Index;
		EXPECT_TRUE(Slots.insert(Slot).second) << "slot " << Slot << " used twice";
		EXPECT_NE(Slot, CVisualId::Button(1)) << Index;
	}
	EXPECT_EQ(static_cast<int>(Slots.size()), RESOURCE_LANGUAGE_SKIN_COUNT);
	EXPECT_EQ(CVisualId::ResourceSlot(-1), -1);
	EXPECT_EQ(CVisualId::ResourceSlot(RESOURCE_LANGUAGE_SKIN_COUNT), -1);

	// The button the room needs and the three hint lines are exactly the slots no
	// resource entry borrows, so an entry and a room object never share an id.
	EXPECT_EQ(CVisualId::ResourceLoadButton(), CVisualId::Button(1));
	EXPECT_EQ(Slots.count(CVisualId::ResourceLoadButton()), 0u);
	std::set<int> HintSlots;
	for(int Index = 0; Index < CVisualId::RESOURCE_HINTS; Index++)
	{
		const int Slot = CVisualId::ResourceHint(Index);
		EXPECT_TRUE(HintSlots.insert(Slot).second) << "hint slot " << Slot << " used twice";
		EXPECT_EQ(Slots.count(Slot), 0u) << "hint slot " << Slot << " is also a resource entry";
		EXPECT_NE(Slot, CVisualId::ResourceLoadButton());
		EXPECT_NE(Slot, CVisualId::Hint()) << "the table commit hint is borrowed by the grid";
	}
	EXPECT_EQ(static_cast<int>(HintSlots.size()), CVisualId::RESOURCE_HINTS);

	// The chat stand-ins are shared with the server authored private messages,
	// which are queued while the viewer sits in this room. A grid entry on one of
	// those slots would take the id the author identity is written to.
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
		EXPECT_EQ(Slots.count(CVisualId::ChatHead(Head)), 0u)
			<< "chat head slot " << Head << " is borrowed by the resource grid";
}

namespace
{
// A projection input for a client without a seat. Every slot has an id, and the
// room offers exactly one button: LOAD, on the middle slot.
CProjectionInput ResourceInput(int ViewerClientId)
{
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[0] = true;
	aOccupied[1] = true;
	CProjectionInput Input;
	BuildVisualIdMap(aOccupied, ViewerClientId, Input.m_aVisualId);
	Input.m_ViewerClientId = ViewerClientId;
	Input.m_SeatCount = 3;
	Input.m_ResourceRoomVisible = true;
	// The settled room shows the whole language list (80 entries). The reveal
	// itself is timed by CResourceRoom; the projection only draws what that
	// state reports.
	Input.m_ResourceVisible = RESOURCE_LANGUAGE_SKIN_COUNT;
	Input.m_ResourceSettled = RESOURCE_LANGUAGE_SKIN_COUNT;
	Input.m_aButtons[1] = true;
	Input.m_apButtonNames[1] = "Load";
	return Input;
}
} // namespace

// The room is a manifest, not a table: exactly one tee per skin plus the single
// room button, each on its borrowed slot, and the ordinary table projection
// never carries a resource entry.
TEST(DouDizhuPresentation, ResourceProjectionListsEverySkinAndTheLoadButton)
{
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CProjectionInput Input = ResourceInput(5);
		Input.m_Language = Language;
		const CProjection Projection = BuildResourceProjection(Input);

		// The room is a manifest, not a table: exactly one tee per language skin,
		// the three hint lines above the room button and the button itself, each
		// on its borrowed slot. The ordinary table projection never carries a
		// resource entry.
		ASSERT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_LANGUAGE_SKIN_COUNT);
		ASSERT_EQ(CountRole(Projection, EVisualRole::BUTTON), 1);
		ASSERT_EQ(CountRole(Projection, EVisualRole::HINT), CVisualId::RESOURCE_HINTS);
		ASSERT_EQ(static_cast<int>(Projection.m_Tees.size()), RESOURCE_LANGUAGE_SKIN_COUNT + CVisualId::RESOURCE_HINTS + 1);

		std::set<int> Ids;
		int ResourceIndex = 0;
		int HintIndex = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			// Every object of one snapshot has its own id, the buttons and the text
			// included.
			EXPECT_TRUE(Ids.insert(Tee.m_Id).second) << "duplicate id " << Tee.m_Id;
			EXPECT_GE(Tee.m_Id, 0);
			EXPECT_LT(Tee.m_Id, MAX_CLIENTS);
			if(Tee.m_Role == EVisualRole::HINT)
			{
				ASSERT_LT(HintIndex, CVisualId::RESOURCE_HINTS);
				EXPECT_EQ(Tee.m_Slot, CVisualId::ResourceHint(HintIndex));
				EXPECT_STREQ(Tee.m_aSkin, "ddz1_transparent");
				EXPECT_EQ(Tee.m_UseCustomColor, 0) << "a custom colour would draw a body over the room";
				EXPECT_EQ(Tee.m_Country, -1);
				EXPECT_GE(Tee.m_RelativeSeat, -1);
				EXPECT_EQ(Tee.m_Seat, -1);
				// A name field holds 15 bytes, not 15 characters: the hint has to fit
				// in bytes or the client truncates the text mid sequence.
				EXPECT_LE(strlen(Tee.m_aName), 15u) << "hint " << HintIndex << " is longer than a name field";
				EXPECT_GT(strlen(Tee.m_aName), 0u) << "hint " << HintIndex;
				EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::RESOURCE_HINT_Y);
				EXPECT_FLOAT_EQ(Tee.m_X, (static_cast<float>(HintIndex) - 1.0f) * CLayout::RESOURCE_HINT_STEP_X);
				HintIndex++;
				continue;
			}
			if(Tee.m_Role != EVisualRole::RESOURCE_SKIN)
				continue;
			ASSERT_EQ(Tee.m_CardIndex, ResourceIndex);
			EXPECT_EQ(Tee.m_Slot, CVisualId::ResourceSlot(ResourceIndex));
			EXPECT_STREQ(Tee.m_aSkin, ResourceSkinNameForLanguage(Language, ResourceIndex));
			if(Language == ELanguage::EN)
				EXPECT_EQ(str_startswith(Tee.m_aSkin, "ddz1_button_zh_"), nullptr) << "English viewer saw a Chinese button";
			else
				EXPECT_EQ(str_startswith(Tee.m_aSkin, "ddz1_button_zh_") != nullptr,
					ResourceIndex >= RESOURCE_FIRST_LABELLED_BUTTON)
					<< "Chinese viewer language buttons at " << ResourceIndex;
			EXPECT_STREQ(Tee.m_aName, "");
			EXPECT_EQ(Tee.m_Seat, -1);
			EXPECT_EQ(Tee.m_Score, ResourceIndex + 1);
			ResourceIndex++;
		}
		EXPECT_EQ(ResourceIndex, RESOURCE_LANGUAGE_SKIN_COUNT);
		EXPECT_EQ(HintIndex, CVisualId::RESOURCE_HINTS);
	}

	// The table projection has no resource entry even when the room is "visible":
	// the flag only selects which builder the controller calls.
	CProjectionInput TableInput = ResourceInput(5);
	TableInput.m_aButtons[1] = false;
	TableInput.m_apButtonNames[1] = nullptr;
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	const CProjection TableProjection = BuildProjection(Session, -1, TableInput);
	EXPECT_EQ(CountRole(TableProjection, EVisualRole::RESOURCE_SKIN), 0);
}

// The grid has to be readable: distinct cells on a fixed pitch, the lowest row
// clear of the local tee, and the room buttons clear of the lowest card row.
TEST(DouDizhuPresentation, ResourceGridClearsTheLocalTeeAndTheButtonRow)
{
	constexpr float HALF_TEE = 32.0f;
	std::set<std::pair<int, int>> Cells;
	int MinRow = RESOURCE_LANGUAGE_SKIN_COUNT, MaxRow = 0;
	float LowestY = -100000.0f;
	for(int Index = 0; Index < RESOURCE_LANGUAGE_SKIN_COUNT; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::ResourceSkinOffset(Index, RESOURCE_LANGUAGE_SKIN_COUNT, &X, &Y);
		EXPECT_TRUE(Cells.insert(std::make_pair(static_cast<int>(X), static_cast<int>(Y))).second) << Index;

		const int Row = Index / CLayout::RESOURCE_COLUMNS;
		const int Col = Index % CLayout::RESOURCE_COLUMNS;
		EXPECT_FLOAT_EQ(X, CLayout::RESOURCE_FIRST_X + CLayout::RESOURCE_STEP_X * Col);
		EXPECT_FLOAT_EQ(Y, CLayout::RESOURCE_FIRST_Y + CLayout::RESOURCE_STEP_Y * Row);
		MinRow = std::min(MinRow, Row);
		MaxRow = std::max(MaxRow, Row);
		LowestY = std::max(LowestY, Y);
	}
	ASSERT_EQ(Cells.size(), RESOURCE_LANGUAGE_SKIN_COUNT);
	EXPECT_EQ(MinRow, 0);
	EXPECT_LT(MaxRow * CLayout::RESOURCE_COLUMNS, RESOURCE_LANGUAGE_SKIN_COUNT);

	// The lowest card row has to end above the tee body, and the tee body has to
	// end above the button row.
	const float GridBottom = LowestY + HALF_TEE;
	const float TeeTop = CLayout::OWN_Y - HALF_TEE;
	const float TeeBottom = CLayout::OWN_Y + HALF_TEE;
	const float ButtonTop = CLayout::BUTTON_Y - HALF_TEE;
	EXPECT_LT(GridBottom, TeeTop) << "the lowest resource row must clear the local tee";
	EXPECT_LT(TeeBottom, ButtonTop) << "the local tee must clear the button row";

	// The room button stays inside the aiming radius, so it is clickable without
	// changing the default cl_mouse_max_distance.
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::ButtonOffset(1, &X, &Y);
		EXPECT_LT(length(vec2(X, Y)), 360.0f) << "the room button is out of reach";
	}
}

// Two viewers get different id maps, and no resource object may take the id of
// the viewer itself or of a client that holds a player: the stock client would
// draw that client's tee twice.
TEST(DouDizhuPresentation, ResourceIdsStayClearOfRealClients)
{
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[0] = true;
	aOccupied[2] = true;
	aOccupied[9] = true;

	for(const int Viewer : {1, 4})
	{
		CProjectionInput Input;
		BuildVisualIdMap(aOccupied, Viewer, Input.m_aVisualId);
		Input.m_ViewerClientId = Viewer;
		Input.m_ResourceVisible = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_ResourceSettled = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Load";
		const CProjection Projection = BuildResourceProjection(Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_LANGUAGE_SKIN_COUNT);
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			EXPECT_NE(Tee.m_Id, Viewer) << "viewer id used as a resource id";
			EXPECT_FALSE(aOccupied[Tee.m_Id < 0 ? 0 : Tee.m_Id]) << "occupied id " << Tee.m_Id << " used by a resource";
		}
	}

	// Building both projections one after the other must not leak state from one
	// into the other: the room reads no session at all.
	CTableSession Session;
	ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
	CProjectionInput Input = ResourceInput(7);
	const CProjection First = BuildResourceProjection(Input);
	const CProjection Second = BuildResourceProjection(Input);
	ASSERT_EQ(First.m_Tees.size(), Second.m_Tees.size());
	for(size_t Index = 0; Index < First.m_Tees.size(); Index++)
	{
		EXPECT_EQ(First.m_Tees[Index].m_Id, Second.m_Tees[Index].m_Id);
		EXPECT_EQ(First.m_Tees[Index].m_Slot, Second.m_Tees[Index].m_Slot);
	}
}

// The room state is a per client view. One client that has not loaded yet must
// not move another client, and a disconnect clears only its own state.
TEST(DouDizhuPresentation, ResourceRoomStateIsPerClient)
{
	CResourceRoom Room;
	EXPECT_FALSE(Room.IsReady(0));
	EXPECT_TRUE(Room.InRoom(0));
	EXPECT_TRUE(Room.InRoom(MAX_CLIENTS - 1));
	EXPECT_FALSE(Room.InRoom(-1));
	EXPECT_FALSE(Room.InRoom(MAX_CLIENTS));
	EXPECT_FALSE(Room.StartLoading(-1, 0));
	EXPECT_FALSE(Room.StartLoading(MAX_CLIENTS, 0));

	// A press starts the reveal once and cannot restart or skip it.
	EXPECT_TRUE(Room.StartLoading(3, 100));
	EXPECT_EQ(Room.Phase(3), EResourcePhase::LOADING);
	EXPECT_FALSE(Room.StartLoading(3, 120));
	EXPECT_EQ(Room.LoadingStartTick(3), 100);
	EXPECT_FALSE(Room.IsReady(4)) << "another client must not share the loading state";

	// The list grows one entry per reveal step and settles one flight later.
	// Written in terms of the constants, so changing the pacing does not silently
	// change what this test asserts.
	EXPECT_EQ(Room.VisibleCount(3, 100), 1);
	EXPECT_EQ(Room.VisibleCount(3, 100 + RESOURCE_REVEAL_STEP_TICKS - 1), 1);
	EXPECT_EQ(Room.VisibleCount(3, 100 + RESOURCE_REVEAL_STEP_TICKS), 2);
	EXPECT_EQ(Room.VisibleCount(3, 100 + 3 * RESOURCE_REVEAL_STEP_TICKS), 4);
	EXPECT_EQ(Room.SettledCount(3, 100), 0);
	// Nothing has settled before the first entry finishes its flight, and the
	// room cannot report itself ready while one entry is still travelling.
	EXPECT_EQ(Room.SettledCount(3, 100 + RESOURCE_ENTRY_FLIGHT_TICKS - 1), 0);
	EXPECT_EQ(Room.SettledCount(3, 100 + RESOURCE_ENTRY_FLIGHT_TICKS), 1);
	EXPECT_FALSE(Room.IsReady(3));

	const int LastVisible = 100 + (RESOURCE_LANGUAGE_SKIN_COUNT - 1) * RESOURCE_REVEAL_STEP_TICKS;
	EXPECT_EQ(Room.VisibleCount(3, LastVisible), RESOURCE_LANGUAGE_SKIN_COUNT);
	EXPECT_FALSE(Room.Tick(3, LastVisible)) << "the last entry is still flying";
	EXPECT_FALSE(Room.IsReady(3));
	const int LastSettled = LastVisible + RESOURCE_ENTRY_FLIGHT_TICKS;
	EXPECT_EQ(Room.SettledCount(3, LastSettled), RESOURCE_LANGUAGE_SKIN_COUNT);
	EXPECT_TRUE(Room.Tick(3, LastSettled));
	EXPECT_TRUE(Room.IsReady(3));
	// A settled list keeps the client in the room: the reveal ends on a visible
	// list and the code gate is what leaves it.
	EXPECT_TRUE(Room.InRoom(3));
	EXPECT_FALSE(Room.HasEnteredLobby(3));
	// READY is not an exit any more. The room offers VERIFY, and only a client
	// that answered the card code may confirm its lobby entry.
	EXPECT_FALSE(Room.ConfirmLobbyEntry(3)) << "a ready client that never verified cannot confirm";
	EXPECT_EQ(Room.Phase(3), EResourcePhase::READY) << "the refused confirmation must not move the phase";
	EXPECT_FALSE(Room.IsVerifying(3));

	// VERIFY opens the code room: the list stays complete and the client stays in
	// the room, but no exit is offered until the answer is accepted.
	EXPECT_TRUE(Room.StartVerification(3));
	EXPECT_EQ(Room.Phase(3), EResourcePhase::VERIFYING);
	EXPECT_TRUE(Room.IsVerifying(3));
	EXPECT_TRUE(Room.IsReady(3)) << "a verifying client has the whole list behind it";
	EXPECT_TRUE(Room.InRoom(3));
	EXPECT_FALSE(Room.HasEnteredLobby(3));
	EXPECT_EQ(Room.VisibleCount(3, LastSettled), RESOURCE_LANGUAGE_SKIN_COUNT);
	EXPECT_EQ(Room.SettledCount(3, LastSettled), RESOURCE_LANGUAGE_SKIN_COUNT);
	// The codes are answered one at a time: a second VERIFY press does nothing.
	EXPECT_FALSE(Room.StartVerification(3));
	EXPECT_EQ(Room.Phase(3), EResourcePhase::VERIFYING);
	// A pending client cannot open the code room either.
	EXPECT_FALSE(Room.StartVerification(4));

	// Only the accepted answer confirms the entry, and the confirmation is what
	// ends the room.
	EXPECT_TRUE(Room.ConfirmLobbyEntry(3));
	EXPECT_FALSE(Room.InRoom(3));
	EXPECT_TRUE(Room.HasEnteredLobby(3));
	EXPECT_FALSE(Room.IsVerifying(3));
	EXPECT_FALSE(Room.ConfirmLobbyEntry(3)) << "a second confirmation must do nothing";
	// A ready client cannot start the reveal again, and clearing one client has
	// no effect on another.
	EXPECT_FALSE(Room.StartLoading(3, LastSettled + 100));
	EXPECT_TRUE(Room.StartLoading(5, 500));
	EXPECT_FALSE(Room.ConfirmLobbyEntry(5)) << "a loading client cannot confirm";
	Room.Clear(3);
	EXPECT_FALSE(Room.IsReady(3));
	EXPECT_EQ(Room.Phase(3), EResourcePhase::PENDING);
	EXPECT_EQ(Room.Phase(5), EResourcePhase::LOADING) << "clearing one client must not clear the other";
	EXPECT_TRUE(Room.ForceReady(5));
	EXPECT_TRUE(Room.IsReady(5));
	EXPECT_FALSE(Room.ForceReady(5)) << "already ready is not a transition";
	Room.ClearAll();
	EXPECT_FALSE(Room.IsReady(5));
	EXPECT_EQ(Room.Phase(5), EResourcePhase::PENDING);
}

// The skin reminder repeats every ten seconds while the client is still PENDING
// (before LOAD is pressed), and stops the moment LOAD starts loading. The pacing
// lives in the room so it can be tested without a server: the first call sends
// at once, the interval is ten seconds of server ticks, and the call itself
// advances the due tick so a caller that asks every tick cannot send a burst.
TEST(DouDizhuPresentation, ResourceSkinReminderPacing)
{
	constexpr int TickSpeed = 50;
	constexpr int Interval = 10 * TickSpeed;
	EXPECT_EQ(CResourceRoom::SkinReminderInterval(TickSpeed), Interval);
	EXPECT_EQ(CResourceRoom::SkinReminderInterval(0), 0);

	CResourceRoom Room;
	// The first eligible call sends immediately, even on tick zero.
	EXPECT_TRUE(Room.ShouldSendSkinReminder(7, 0, TickSpeed));
	// The window is exact: one tick short is silent, the interval itself sends.
	EXPECT_FALSE(Room.ShouldSendSkinReminder(7, Interval - 1, TickSpeed));
	EXPECT_TRUE(Room.ShouldSendSkinReminder(7, Interval, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(7, Interval + 1, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(7, 2 * Interval - 1, TickSpeed));
	EXPECT_TRUE(Room.ShouldSendSkinReminder(7, 2 * Interval, TickSpeed));

	// A second client keeps its own schedule; one client's send must not delay the
	// other one's first message.
	EXPECT_TRUE(Room.ShouldSendSkinReminder(8, Interval, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(8, Interval + 1, TickSpeed));

	// Invalid ids and a stopped clock send nothing.
	EXPECT_FALSE(Room.ShouldSendSkinReminder(-1, 0, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(MAX_CLIENTS, 0, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(9, 0, 0));

	// Pressing LOAD ends the reminders immediately: LOADING, READY, VERIFYING and
	// ENTERED are all silent.
	Room.ClearAll();
	EXPECT_TRUE(Room.ShouldSendSkinReminder(4, 0, TickSpeed));
	EXPECT_TRUE(Room.StartLoading(4, 100));
	EXPECT_EQ(Room.Phase(4), EResourcePhase::LOADING);
	EXPECT_FALSE(Room.ShouldSendSkinReminder(4, 100, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(4, 100 + Interval, TickSpeed));
	const int LastSettled = 100 + (RESOURCE_LANGUAGE_SKIN_COUNT - 1) * RESOURCE_REVEAL_STEP_TICKS + RESOURCE_ENTRY_FLIGHT_TICKS;
	EXPECT_TRUE(Room.Tick(4, LastSettled));
	EXPECT_EQ(Room.Phase(4), EResourcePhase::READY);
	EXPECT_FALSE(Room.ShouldSendSkinReminder(4, LastSettled + Interval, TickSpeed));
	EXPECT_TRUE(Room.StartVerification(4));
	EXPECT_EQ(Room.Phase(4), EResourcePhase::VERIFYING);
	EXPECT_FALSE(Room.ShouldSendSkinReminder(4, LastSettled + 2 * Interval, TickSpeed));
	EXPECT_TRUE(Room.ConfirmLobbyEntry(4));
	EXPECT_EQ(Room.Phase(4), EResourcePhase::ENTERED);
	EXPECT_FALSE(Room.ShouldSendSkinReminder(4, LastSettled + 10 * Interval, TickSpeed));
	// A disabled room marks the client as already in the lobby, which is the same
	// silent state.
	Room.Clear(5);
	EXPECT_TRUE(Room.ForceReady(5));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(5, 0, TickSpeed));

	// A reconnect starts a fresh PENDING schedule instead of inheriting a due tick
	// that a previous connection already used.
	Room.ClearAll();
	EXPECT_TRUE(Room.ShouldSendSkinReminder(6, 0, TickSpeed));
	EXPECT_FALSE(Room.ShouldSendSkinReminder(6, 1, TickSpeed));
	Room.Clear(6);
	EXPECT_TRUE(Room.ShouldSendSkinReminder(6, 1, TickSpeed)) << "a cleared connection reminds at once";
	EXPECT_FALSE(Room.ShouldSendSkinReminder(6, 1 + Interval - 1, TickSpeed));
	EXPECT_TRUE(Room.ShouldSendSkinReminder(6, 1 + Interval, TickSpeed));
}

// The two download bases a client is told to use come from two independent
// options. A missing trailing slash is added because the client glues the file
// name onto the base, and an unset community base keeps deriving the path the
// previous revision hard-coded, so an older configuration still works.
TEST(DouDizhuPresentation, ResolveSkinDownloadUrls)
{
	// Nothing configured: both bases absent and empty, so the caller can fall back
	// to the addresses of `version.h` or report the missing configuration.
	for(const auto &[pBase, pCommunity] : {std::pair<const char *, const char *>{"", ""}, {nullptr, nullptr}})
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls(pBase, pCommunity);
		EXPECT_FALSE(Urls.m_HasBase);
		EXPECT_FALSE(Urls.m_HasCommunity);
		EXPECT_STREQ(Urls.m_aBase, "");
		EXPECT_STREQ(Urls.m_aCommunity, "");
	}

	// A plain base without the community option derives `<base>community/`, which
	// is what the site publishes and what the previous revision assumed.
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls("https://example.com/skins", "");
		EXPECT_TRUE(Urls.m_HasBase);
		EXPECT_STREQ(Urls.m_aBase, "https://example.com/skins/");
		EXPECT_TRUE(Urls.m_HasCommunity);
		EXPECT_STREQ(Urls.m_aCommunity, "https://example.com/skins/community/");
	}

	// An already terminated base must not gain a second slash in the derived path.
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls("https://example.com/skins/", "");
		EXPECT_STREQ(Urls.m_aBase, "https://example.com/skins/");
		EXPECT_STREQ(Urls.m_aCommunity, "https://example.com/skins/community/");
	}

	// A configured community base is used as given: a separate host or path stays
	// separate, and no `community/` is appended to it.
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls("https://cdn1.example/skins", "https://cdn2.example/comm");
		EXPECT_TRUE(Urls.m_HasBase);
		EXPECT_STREQ(Urls.m_aBase, "https://cdn1.example/skins/");
		EXPECT_TRUE(Urls.m_HasCommunity);
		EXPECT_STREQ(Urls.m_aCommunity, "https://cdn2.example/comm/");
	}

	// Terminated inputs stay untouched; a missing slash is the only thing added.
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls("https://cdn1.example/skins/", "https://cdn2.example/comm/");
		EXPECT_STREQ(Urls.m_aBase, "https://cdn1.example/skins/");
		EXPECT_STREQ(Urls.m_aCommunity, "https://cdn2.example/comm/");
	}

	// Only the community base configured: the plain one stays absent, and no
	// community path is derived from a base that does not exist.
	{
		const CSkinDownloadUrls Urls = ResolveSkinDownloadUrls("", "https://cdn2.example/comm");
		EXPECT_FALSE(Urls.m_HasBase);
		EXPECT_STREQ(Urls.m_aBase, "");
		EXPECT_TRUE(Urls.m_HasCommunity);
		EXPECT_STREQ(Urls.m_aCommunity, "https://cdn2.example/comm/");
	}
}

// The two walkable rooms are the only views that keep DDNet's own movement,
// hook and weapon play. Direction, jump, hook, cursor, flags, fire and weapon
// keys all survive; project tees carry no-collision flags and CRoomFireFilter
// keeps a UI click from firing.
TEST(DouDizhuInput, NeutralizeRoomKeepsMovementAndCursor)
{
	CNetObj_PlayerInput Input = {};
	Input.m_Direction = 1;
	Input.m_Jump = 1;
	Input.m_Fire = 3;
	Input.m_Hook = 1;
	Input.m_TargetX = 123;
	Input.m_TargetY = -45;
	Input.m_PlayerFlags = PLAYERFLAG_IN_MENU | PLAYERFLAG_CHATTING;
	Input.m_WantedWeapon = 2;
	Input.m_NextWeapon = 1;
	Input.m_PrevWeapon = 1;

	NeutralizeRoomInput(&Input);

	EXPECT_EQ(Input.m_Direction, 1) << "walking is the point of the room";
	EXPECT_EQ(Input.m_Jump, 1) << "jump belongs to the room's physics";
	EXPECT_EQ(Input.m_TargetX, 123) << "the cursor is the pointer, not an action";
	EXPECT_EQ(Input.m_TargetY, -45);
	EXPECT_EQ(Input.m_PlayerFlags, PLAYERFLAG_IN_MENU | PLAYERFLAG_CHATTING) << "menu and chat focus must reach the server";
	EXPECT_EQ(Input.m_Fire, 3) << "fire belongs to the room's weapons";
	EXPECT_EQ(Input.m_Hook, 1) << "hook belongs to the walkable room";
	EXPECT_EQ(Input.m_WantedWeapon, 2);
	EXPECT_EQ(Input.m_NextWeapon, 1);
	EXPECT_EQ(Input.m_PrevWeapon, 1);
}

// Projected tees are UI objects: their DDNetCharacter flags disable collision
// and weapon/hook hits so client prediction ignores them, while keeping SOLO and
// MOVEMENTS_DISABLED off so cards and buttons keep their normal appearance.
TEST(DouDizhuPresentation, ProjectedCharacterFlagsDisableCollisionWithoutChangingAppearance)
{
	const int Flags = ProjectedCharacterFlags();
	EXPECT_NE(Flags & CHARACTERFLAG_COLLISION_DISABLED, 0);
	EXPECT_NE(Flags & CHARACTERFLAG_HOOK_HIT_DISABLED, 0);
	EXPECT_NE(Flags & CHARACTERFLAG_HAMMER_HIT_DISABLED, 0);
	EXPECT_NE(Flags & CHARACTERFLAG_GRENADE_HIT_DISABLED, 0);
	EXPECT_NE(Flags & CHARACTERFLAG_SHOTGUN_HIT_DISABLED, 0);
	EXPECT_NE(Flags & CHARACTERFLAG_LASER_HIT_DISABLED, 0);
	EXPECT_EQ(Flags & CHARACTERFLAG_SOLO, 0);
	EXPECT_EQ(Flags & CHARACTERFLAG_MOVEMENTS_DISABLED, 0);
	EXPECT_EQ(Flags & CHARACTERFLAG_SUPER, 0);
}

// The table and the spectator view are fixed compositions: the local tee is the
// anchor every projected offset is measured from, so it must not walk or jump.
// The flags and the cursor still have to survive, otherwise a player could not
// open the chat or the scoreboard while sitting at the table.
TEST(DouDizhuInput, NeutralizeFixedViewClearsMovementKeepsFlagsAndCursor)
{
	CNetObj_PlayerInput Input = {};
	Input.m_Direction = -1;
	Input.m_Jump = 1;
	Input.m_Fire = 5;
	Input.m_Hook = 1;
	Input.m_TargetX = -200;
	Input.m_TargetY = 90;
	Input.m_PlayerFlags = PLAYERFLAG_SCOREBOARD;
	Input.m_WantedWeapon = 3;
	Input.m_NextWeapon = 2;
	Input.m_PrevWeapon = 1;

	NeutralizeFixedViewInput(&Input);

	EXPECT_EQ(Input.m_Direction, 0) << "the table anchor must not move";
	EXPECT_EQ(Input.m_Jump, 0);
	EXPECT_EQ(Input.m_Fire, 0);
	EXPECT_EQ(Input.m_Hook, 0);
	EXPECT_EQ(Input.m_WantedWeapon, 0);
	EXPECT_EQ(Input.m_NextWeapon, 0);
	EXPECT_EQ(Input.m_PrevWeapon, 0);
	EXPECT_EQ(Input.m_TargetX, -200) << "the table is aimed with the cursor";
	EXPECT_EQ(Input.m_TargetY, 90);
	EXPECT_EQ(Input.m_PlayerFlags, PLAYERFLAG_SCOREBOARD) << "clearing the flags would break chat and the scoreboard";
}

// The room fire filter shields UI button clicks from the hammer and gun while
// keeping real clicks as ordinary fire counter transitions. Ghost shots from a
// zeroed counter or from a release edge must never appear.
TEST(DouDizhuInput, RoomFireFilterSuppressesUiClicksWithoutGhostShots)
{
	const auto Make = [](int Fire) {
		CNetObj_PlayerInput Input = {};
		Input.m_Fire = Fire;
		return Input;
	};

	// A normal world click: press, hold, release yields exactly one press.
	{
		CRoomFireFilter Filter;
		CNetObj_PlayerInput Prev = Make(0);
		Filter.Update(Prev, Make(1), false);
		EXPECT_EQ(Filter.Value(), 1);
		EXPECT_EQ(CountInput(Prev.m_Fire, Filter.Value()).m_Presses, 1);
		Filter.Update(Make(1), Make(1), false);
		EXPECT_EQ(Filter.Value(), 1);
		Filter.Update(Make(1), Make(2), false);
		EXPECT_EQ(Filter.Value(), 2);
		EXPECT_EQ(CountInput(1, Filter.Value()).m_Presses, 0);
	}

	// A UI click on a button: press and release produce no press at all.
	{
		CRoomFireFilter Filter;
		CNetObj_PlayerInput Prev = Make(0);
		Filter.Update(Prev, Make(1), true);
		EXPECT_EQ(Filter.Value(), 0);
		EXPECT_EQ(CountInput(Prev.m_Fire, Filter.Value()).m_Presses, 0);
		Filter.Update(Make(1), Make(2), true);
		EXPECT_EQ(Filter.Value(), 0);
		EXPECT_EQ(CountInput(0, Filter.Value()).m_Presses, 0);
	}

	// A single packet click (press and release inside one tick) counts once when
	// it is a world click and zero times when the UI consumed it.
	{
		CRoomFireFilter Filter;
		Filter.Update(Make(0), Make(2), false);
		EXPECT_EQ(Filter.Value(), 2);
		EXPECT_EQ(CountInput(0, Filter.Value()).m_Presses, 1);
	}
	{
		CRoomFireFilter Filter;
		Filter.Update(Make(0), Make(2), true);
		EXPECT_EQ(Filter.Value(), 0);
		EXPECT_EQ(CountInput(0, Filter.Value()).m_Presses, 0);
	}

	// INPUT_STATE_MASK wrap-around: a held odd state and a wrapping press.
	{
		CRoomFireFilter Filter;
		Filter.Update(Make(62), Make(63), false);
		EXPECT_EQ(Filter.Value(), 1);
		EXPECT_EQ(CountInput(0, Filter.Value()).m_Presses, 1);
		Filter.Update(Make(63), Make(0), false);
		EXPECT_EQ(Filter.Value(), 2);
		EXPECT_EQ(CountInput(1, Filter.Value()).m_Presses, 0);
		Filter.Update(Make(0), Make(1), false);
		EXPECT_EQ(Filter.Value(), 3);
		EXPECT_EQ(CountInput(2, Filter.Value()).m_Presses, 1);
	}

	// A UI press arriving while the output holds an odd state closes that state
	// so the release cannot become a fresh press edge.
	{
		CRoomFireFilter Filter;
		Filter.Update(Make(0), Make(1), false);
		EXPECT_EQ(Filter.Value(), 1);
		Filter.Update(Make(1), Make(2), true);
		EXPECT_EQ(Filter.Value(), 2);
		EXPECT_EQ(CountInput(1, Filter.Value()).m_Presses, 0);
		EXPECT_EQ(CountInput(0, Filter.Value()).m_Presses, 1);
	}

	// Reset returns to the neutral counter.
	{
		CRoomFireFilter Filter;
		Filter.Update(Make(0), Make(1), false);
		ASSERT_NE(Filter.Value(), 0);
		Filter.Reset();
		EXPECT_EQ(Filter.Value(), 0);
	}
}

// Opening the scoreboard (Tab) or any UI focus re-bases the fire filter on the
// counter the character already accepted instead of clearing it to zero. Clearing
// it would make CountInput wrap from an even value through odd presses and swing
// the hammer.
TEST(DouDizhuInput, RoomFireFilterContinuesFromAcceptedCounter)
{
	// An even accepted counter stays unchanged; an odd held counter is closed
	// forward by one release step without producing a press.
	{
		CRoomFireFilter Filter;
		Filter.ContinueFrom(2);
		EXPECT_EQ(Filter.Value(), 2);
		EXPECT_EQ(CountInput(2, Filter.Value()).m_Presses, 0);
		Filter.ContinueFrom(3);
		EXPECT_EQ(Filter.Value(), 4);
		EXPECT_EQ(CountInput(3, Filter.Value()).m_Presses, 0);
		EXPECT_EQ(CountInput(3, Filter.Value()).m_Releases, 1);
	}
	// Wrapping at the top of the counter mask is a release only.
	{
		CRoomFireFilter Filter;
		Filter.ContinueFrom(63);
		EXPECT_EQ(Filter.Value(), 0);
		EXPECT_EQ(CountInput(63, Filter.Value()).m_Presses, 0);
		EXPECT_EQ(CountInput(63, Filter.Value()).m_Releases, 1);
	}
	// The full Tab scenario: a world click left the accepted counter at 2, then
	// the UI gains focus and the raw counter changes to 6. None of these packets
	// may produce a press.
	{
		CRoomFireFilter Filter;
		Filter.Reset();
		Filter.UpdatePress(true, true);
		EXPECT_EQ(Filter.Value(), 1);
		Filter.UpdatePress(false, false);
		EXPECT_EQ(Filter.Value(), 2);
		Filter.ContinueFrom(2);
		// Focused raw packets never advance the filter; even a raw mismatch is
		// re-based on the character's accepted counter again.
		Filter.UpdatePress(false, false);
		EXPECT_EQ(Filter.Value(), 2);
		Filter.ContinueFrom(2);
		EXPECT_EQ(CountInput(2, Filter.Value()).m_Presses, 0);
		// A UI click after focus is consumed, so it leaves the counter closed.
		Filter.UpdatePress(false, true);
		EXPECT_EQ(Filter.Value(), 2);
		Filter.UpdatePress(false, false);
		EXPECT_EQ(Filter.Value(), 2);
		// A fresh gameplay press after focus begins still advances by one.
		Filter.UpdatePress(true, true);
		EXPECT_EQ(Filter.Value(), 3);
		EXPECT_EQ(CountInput(2, Filter.Value()).m_Presses, 1);
	}
	// UpdatePress semantics: held press yields odd, single-packet click yields even.
	{
		CRoomFireFilter Filter;
		Filter.ContinueFrom(2);
		Filter.UpdatePress(true, true);
		EXPECT_EQ(Filter.Value(), 3);
		Filter.UpdatePress(false, true);
		EXPECT_EQ(Filter.Value(), 3);
		Filter.UpdatePress(false, false);
		EXPECT_EQ(Filter.Value(), 4);
		EXPECT_EQ(CountInput(3, Filter.Value()).m_Presses, 0);
		Filter.UpdatePress(true, false);
		EXPECT_EQ(Filter.Value(), 6);
		EXPECT_EQ(CountInput(4, Filter.Value()).m_Presses, 1);
	}
}

// The three room hints are captions of the room button, so they share its row
// instead of floating in the band under the grid. Only the button is hit tested;
// the bodies are the fully transparent skin and carry nothing but their plate.
// A tee-sized step keeps the invisible bodies apart but still overlaps the
// plates, whose text is wider than one tee, so the captions need a wider pitch:
// they sit at -260, 0 and +260.
TEST(DouDizhuPresentation, ResourceHintsShareTheButtonRow)
{
	EXPECT_FLOAT_EQ(CLayout::RESOURCE_HINT_Y, CLayout::BUTTON_Y);
	EXPECT_GE(CLayout::RESOURCE_HINT_STEP_X, 240.0f) << "a tee-sized step overlaps the caption text";

	CProjectionInput Input = ResourceInput(5);
	const CProjection Projection = BuildResourceProjection(Input);
	int Hints = 0;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::HINT)
			continue;
		EXPECT_FLOAT_EQ(Tee.m_X, (static_cast<float>(Hints) - 1.0f) * CLayout::RESOURCE_HINT_STEP_X);
		EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::BUTTON_Y) << "hint " << Hints;
		EXPECT_STREQ(Tee.m_aSkin, "ddz1_transparent");
		Hints++;
	}
	EXPECT_EQ(Hints, CVisualId::RESOURCE_HINTS);

	// The same row must not turn the hint into a pressable object. The middle
	// line is the button itself, so its slot answers for the button; the two side
	// lines are outside every button and answer for nothing.
	EXPECT_EQ(HitTestButton(Input, 0.0f, CLayout::BUTTON_Y), 1);
	EXPECT_EQ(HitTestButton(Input, -CLayout::RESOURCE_HINT_STEP_X, CLayout::BUTTON_Y), -1);
	EXPECT_EQ(HitTestButton(Input, CLayout::RESOURCE_HINT_STEP_X, CLayout::BUTTON_Y), -1);
}

// Only the viewer's own body is replaced while that viewer spectates. Every
// other object keeps its own skin, and the replacement is the transparent atlas,
// so the custom colour and the real `TeeInfos` stay untouched.
TEST(DouDizhuPresentation, LocalProjectionSkinOnlyHidesTheOwnSpectator)
{
	EXPECT_STREQ(LocalProjectionSkin(true, "ddz1_jb"), "ddz1_transparent");
	EXPECT_STREQ(LocalProjectionSkin(true, ""), "ddz1_transparent");
	EXPECT_STREQ(LocalProjectionSkin(true, nullptr), "ddz1_transparent");
	EXPECT_STREQ(LocalProjectionSkin(false, "ddz1_jb"), "ddz1_jb");
	EXPECT_STREQ(LocalProjectionSkin(false, ""), "default");
	EXPECT_STREQ(LocalProjectionSkin(false, nullptr), "default");
	EXPECT_STREQ(LocalProjectionSkin(true, true, "ddz1_jb"), "ddz1_transparent");
	EXPECT_STREQ(LocalProjectionSkin(false, true, "ddz1_jb"), "Robot");
	EXPECT_STREQ(LocalProjectionSkin(false, true, ""), "Robot");
	EXPECT_STREQ(LocalProjectionSkin(false, true, nullptr), "Robot");
	EXPECT_STREQ(LocalProjectionSkin(false, false, "ddz1_jb"), "ddz1_jb");
	EXPECT_STREQ(LocalProjectionSkin(false, false, ""), "default");
	EXPECT_STREQ(LocalProjectionSkin(false, false, nullptr), "default");
}

TEST(DouDizhuPresentation, DelegatedSeatUsesRobotSkinAndClearsCustomColor)
{
	CVisualIdentity Identity;
	Identity.m_Valid = true;
	str_copy(Identity.m_aName, "Alice");
	str_copy(Identity.m_aClan, "Clan");
	Identity.m_Country = 42;
	str_copy(Identity.m_aSkin, "cammo");
	Identity.m_UseCustomColor = 1;
	Identity.m_ColorBody = 12345;
	Identity.m_ColorFeet = 67890;

	// Non-delegated identity keeps its skin and custom colors.
	CVisualIdentity Unchanged = Identity;
	ApplyDelegatedSkinOverride(Unchanged, false);
	EXPECT_STREQ(Unchanged.m_aSkin, "cammo");
	EXPECT_EQ(Unchanged.m_UseCustomColor, 1);
	EXPECT_EQ(Unchanged.m_ColorBody, 12345);
	EXPECT_EQ(Unchanged.m_ColorFeet, 67890);

	// Invalid identity is untouched even when Delegated is true.
	CVisualIdentity Invalid;
	ApplyDelegatedSkinOverride(Invalid, true);
	EXPECT_FALSE(Invalid.m_Valid);
	EXPECT_STREQ(Invalid.m_aSkin, "");

	// Delegated human identity switches to Robot skin and clears custom colors.
	ApplyDelegatedSkinOverride(Identity, true);
	EXPECT_TRUE(Identity.m_Valid);
	EXPECT_STREQ(Identity.m_aName, "Alice");
	EXPECT_STREQ(Identity.m_aClan, "Clan");
	EXPECT_EQ(Identity.m_Country, 42);
	EXPECT_STREQ(Identity.m_aSkin, "Robot");
	EXPECT_EQ(Identity.m_UseCustomColor, 0);
	EXPECT_EQ(Identity.m_ColorBody, 0);
	EXPECT_EQ(Identity.m_ColorFeet, 0);
}

// The room hints and the code prompt are written by the mod, so they follow the
// language of the viewer. Every section is a single name field, which holds 15
// bytes: too long a string would be cut by the client mid sequence.
TEST(DouDizhuPresentation, WrittenLabelsFollowTheLanguage)
{
	const char *const s_apHintsEn[] = {"F1: see PM", "Follow PM", "F1: skin URL"};
	const char *const s_apHintsZh[] = {"按F1看私聊", "按私聊操作", "F1设皮肤URL"};
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CProjectionInput Input = ResourceInput(5);
		Input.m_Language = Language;
		const CProjection Projection = BuildResourceProjection(Input);
		int Hints = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::HINT)
				continue;
			ASSERT_LT(Hints, CVisualId::RESOURCE_HINTS);
			const char *pExpected = Language == ELanguage::ZH ? s_apHintsZh[Hints] : s_apHintsEn[Hints];
			EXPECT_STREQ(Tee.m_aName, pExpected) << "hint " << Hints;
			EXPECT_LE(std::strlen(Tee.m_aName), 15u) << "hint " << Hints << " is longer than a name field";
			Hints++;
		}
		EXPECT_EQ(Hints, CVisualId::RESOURCE_HINTS);
	}

	const char *const s_apPromptEn[] = {"IN ORDER", "CLICK THE", "CARDS"};
	const char *const s_apPromptZh[] = {"请按顺序", "点击以下", "卡牌"};
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CVerificationRoom Room;
		ASSERT_TRUE(Room.Begin(0, s_aSeed));
		CProjectionInput Input;
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = true;
		BuildVisualIdMap(aOccupied, 0, Input.m_aVisualId);
		Input.m_ViewerClientId = 0;
		Input.m_SeatCount = 3;
		Input.m_Language = Language;
		Input.m_pVerification = &Room.Challenge(0);
		Input.m_VerificationVisible = true;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Confirm";
		const CProjection Projection = BuildVerificationProjection(Input);
		int Prompt = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::HINT)
				continue;
			// The four hint objects are three prompt sections plus the status, so
			// only the first three are compared against the prompt.
			if(Prompt >= 3)
				break;
			const char *pExpected = Language == ELanguage::ZH ? s_apPromptZh[Prompt] : s_apPromptEn[Prompt];
			EXPECT_STREQ(Tee.m_aName, pExpected) << "prompt " << Prompt;
			EXPECT_LE(std::strlen(Tee.m_aName), 15u) << "prompt " << Prompt;
			Prompt++;
		}
		EXPECT_EQ(Prompt, 3);
	}
}

// The commit hint and the watcher overflow are the two remaining labels the mod
// writes. The overflow indicator is a single object, so it is the same text in
// every table view for one language.
TEST(DouDizhuPresentation, HintAndOverflowFollowTheLanguage)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CTestInput Acting;
		Acting.SyncWithSession(Session);
		Acting.m_Input.m_ViewerActs = true;
		Acting.m_Input.m_Language = Language;
		const CProjection Projection = BuildProjection(Session, 0, Acting.m_Input);
		const char *pExpected = Language == ELanguage::ZH ? "空格/点击" : "SPACE / CLICK";
		int Hints = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::HINT)
				continue;
			EXPECT_STREQ(Tee.m_aName, pExpected);
			EXPECT_LE(std::strlen(Tee.m_aName), 15u);
			Hints++;
		}
		EXPECT_EQ(Hints, 1);
	}

	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CTestInput Test = MakeSpectatorInput(CVisualId::SPECTATORS_SHOWN + 1);
		FillSpectator(Test, CVisualId::SPECTATORS_SHOWN + 1);
		Test.m_Input.m_Language = Language;
		const CProjection Projection = BuildProjection(CTableSession(), -1, Test.m_Input);
		const std::vector<const CVisualTee *> Watchers = SpectatorTees(Projection);
		ASSERT_EQ(Watchers.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN + 1));
		const char *pExpected = Language == ELanguage::ZH ? "超出5个" : "More than 5";
		EXPECT_STREQ(Watchers.back()->m_aName, pExpected);
		EXPECT_LE(std::strlen(Watchers.back()->m_aName), 15u);
	}
}

// A seat plate names the role in the viewer's language. The English form stays
// the international one, and the Chinese form still fits the name field.
TEST(DouDizhuPresentation, SeatRoleLabelsFollowTheLanguage)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_Language = Language;
		const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);
		int Roles = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role != EVisualRole::SEAT_LABEL)
				continue;
			const bool IsLandlord = Tee.m_Seat == Landlord;
			const char *pExpected = Language == ELanguage::ZH ? (IsLandlord ? "地主" : "农民") :
															(IsLandlord ? "LANDLORD" : "FARMER");
			EXPECT_STREQ(Tee.m_aName, pExpected) << "seat " << Tee.m_Seat;
			EXPECT_LE(std::strlen(Tee.m_aName), 15u);
			Roles++;
		}
		EXPECT_EQ(Roles, 3);
	}
}

// A projection input starts in English: the controller overwrites it with the
// language of the viewer, and a demo client that has no country reads English.
TEST(DouDizhuPresentation, ProjectionInputDefaultsToEnglish)
{
	CProjectionInput Input;
	EXPECT_EQ(Input.m_Language, ELanguage::EN);
}

// The server authored private messages are printed by the client under the name
// of the snapshot identity the message names. That identity has to be localized,
// so a Chinese client reads 系统 and every other client reads system; the name is
// also the only thing that distinguishes these lines from ordinary chat.
TEST(DouDizhuPresentation, SystemAuthorIsLocalizedAndCarriesNoCountry)
{
	const CVisualIdentity English = SystemAuthorIdentity(ELanguage::EN);
	EXPECT_TRUE(English.m_Valid);
	EXPECT_STREQ(English.m_aName, "system");
	EXPECT_EQ(English.m_Country, -1) << "a country flag would claim a real player";

	const CVisualIdentity Chinese = SystemAuthorIdentity(ELanguage::ZH);
	EXPECT_TRUE(Chinese.m_Valid);
	EXPECT_STREQ(Chinese.m_aName, "系统");
	EXPECT_EQ(Chinese.m_Country, -1);
}

// Only the received-whisper channel is the private message the player sees
// highlighted with a sound. Every other team is ordinary chat and must keep
// using the normal server message path.
TEST(DouDizhuPresentation, OnlyTheReceivedWhisperTeamIsASystemWhisper)
{
	EXPECT_TRUE(IsSystemWhisperTeam(TEAM_WHISPER_RECV));
	EXPECT_FALSE(IsSystemWhisperTeam(TEAM_WHISPER_SEND));
	EXPECT_FALSE(IsSystemWhisperTeam(TEAM_ALL));
	EXPECT_FALSE(IsSystemWhisperTeam(TEAM_SPECTATORS));
}

namespace
{
// One view is free of chat stand-ins when every projected object owns a valid id
// of its own and none of the four chat slots maps to any of those ids. The ids of
// the chat slots also stay clear of the viewer itself, because the stock path
// already snaps that client's own player.
void ExpectChatHeadsFree(const CProjection &Projection, const int *pVisualId, int ViewerClientId, const char *pView)
{
	std::set<int> Ids;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		EXPECT_GE(Tee.m_Id, 0) << pView << ": role " << VisualRoleName(Tee.m_Role);
		EXPECT_LT(Tee.m_Id, MAX_CLIENTS) << pView << ": role " << VisualRoleName(Tee.m_Role);
		EXPECT_TRUE(Ids.insert(Tee.m_Id).second) << pView << ": duplicate id " << Tee.m_Id
											    << " of role " << VisualRoleName(Tee.m_Role);
	}

	std::set<int> ChatIds;
	for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
	{
		const int Id = pVisualId[CVisualId::ChatHead(Head)];
		EXPECT_GE(Id, 0) << pView << ": chat head " << Head << " has no client id";
		EXPECT_LT(Id, MAX_CLIENTS) << pView << ": chat head " << Head;
		EXPECT_NE(Id, ViewerClientId) << pView << ": chat head " << Head << " uses the viewer id";
		EXPECT_TRUE(ChatIds.insert(Id).second) << pView << ": chat head " << Head << " reuses id " << Id;
		EXPECT_EQ(Ids.count(Id), 0u) << pView << ": chat head " << Head << " shares id " << Id
										  << " with a projected object";
	}
}
} // namespace

// The two walkable rooms forward the real player objects of the peers standing in
// them, so those peers keep their own client ids. The budget is what keeps a full
// room from costing a card, a button or a chat slot: the id map must never hand
// out an id that a visible peer still owns, or the same id would be written twice
// into one snapshot and the client would reject the frame on every CRC.
TEST(DouDizhuPresentation, RoomPeerVisibilityCapsPreserveResourceAndLobbySlots)
{
	// The limits are derived from the slot layout, so a change of the layout moves
	// them. These values pin the current arithmetic.
	EXPECT_EQ(MaxResourceViewSlot(), 91);
	EXPECT_EQ(RESOURCE_REQUIRED_SLOTS, 92);
	EXPECT_EQ(MAX_RESOURCE_ROOM_PEERS, MAX_CLIENTS - 1 - 92);
	EXPECT_EQ(MaxLobbyViewSlot(), 60);
	EXPECT_EQ(LOBBY_REQUIRED_SLOTS, 61);
	EXPECT_EQ(MAX_LOBBY_ROOM_PEERS, MAX_CLIENTS - 1 - 61);

	// The selection rule itself: lowest ids win, the viewer never takes a place of
	// its own budget, and a peer outside the budget is hidden.
	{
		bool aEligible[MAX_CLIENTS] = {};
		for(int Client = 10; Client < 20; Client++)
			aEligible[Client] = true;
		EXPECT_FALSE(IsRoomPeerVisible(nullptr, 10, 11, 3)) << "no eligibility set, nothing is visible";
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 10, 10, 3)) << "a viewer is not its own peer";
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 10, 9, 3)) << "an ineligible id is never visible";
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 10, MAX_CLIENTS, 3)) << "an out of range id is never visible";
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 10, 11, 0)) << "a zero budget admits nobody";
		EXPECT_TRUE(IsRoomPeerVisible(aEligible, 10, 11, 3));
		EXPECT_TRUE(IsRoomPeerVisible(aEligible, 10, 13, 3));
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 10, 14, 3)) << "the fourth peer is over the budget";
		// The viewer's own id does not consume a place: a viewer in the middle of
		// the list still sees the same three lowest peers.
		EXPECT_TRUE(IsRoomPeerVisible(aEligible, 12, 13, 3));
		EXPECT_TRUE(IsRoomPeerVisible(aEligible, 12, 11, 3));
		EXPECT_FALSE(IsRoomPeerVisible(aEligible, 12, 14, 3));
	}

	// The resource room at its budget: the viewer plus the maximum number of peers
	// are real clients, and the full 84 entry manifest still fits.
	{
		constexpr int Viewer = 5;
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[Viewer] = true;
		int Assigned = 0;
		for(int Client = 0; Client < MAX_CLIENTS && Assigned < MAX_RESOURCE_ROOM_PEERS; Client++)
		{
			if(Client == Viewer)
				continue;
			aOccupied[Client] = true;
			Assigned++;
		}
		ASSERT_EQ(Assigned, MAX_RESOURCE_ROOM_PEERS);

		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::RESOURCE, -1, 3, aAllowed);
		CProjectionInput Input;
		BuildVisualIdMapForSlots(aOccupied, aAllowed, Viewer, Input.m_aVisualId, ViewProjectsPeople(EVisualView::RESOURCE));
		Input.m_ViewerClientId = Viewer;
		Input.m_SeatCount = 3;
		Input.m_ResourceVisible = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_ResourceSettled = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Load";
		const CProjection Projection = BuildResourceProjection(Input);

		EXPECT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_LANGUAGE_SKIN_COUNT) << "a full room must not cost a resource entry";
		EXPECT_EQ(CountRole(Projection, EVisualRole::HINT), CVisualId::RESOURCE_HINTS);
		EXPECT_EQ(CountRole(Projection, EVisualRole::BUTTON), 1);
		ExpectChatHeadsFree(Projection, Input.m_aVisualId, Viewer, "resource room at peer budget");
		for(const CVisualTee &Tee : Projection.m_Tees)
			EXPECT_FALSE(aOccupied[Tee.m_Id]) << "a resource object took the id of a visible peer";
		for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
			EXPECT_FALSE(aOccupied[Input.m_aVisualId[CVisualId::ChatHead(Head)]]) << "a chat head took the id of a visible peer";
	}

	// The lobby at its budget: every mapped view still fits its allowed slots even
	// with a crowded server, and no object takes an occupied client id.
	{
		constexpr int Viewer = 5;
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[Viewer] = true;
		int Assigned = 0;
		for(int Client = 0; Client < MAX_CLIENTS && Assigned < MAX_LOBBY_ROOM_PEERS; Client++)
		{
			if(Client == Viewer)
				continue;
			aOccupied[Client] = true;
			Assigned++;
		}
		ASSERT_EQ(Assigned, MAX_LOBBY_ROOM_PEERS);

		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::LOBBY, -1, 3, aAllowed);
		CTestInput Test;
		BuildVisualIdMapForSlots(aOccupied, aAllowed, Viewer, Test.m_Input.m_aVisualId, ViewProjectsPeople(EVisualView::LOBBY));
		Test.m_Input.m_ViewerClientId = Viewer;
		Test.m_Input.m_SeatCount = 3;
		Test.m_Input.m_aButtons[1] = true;
		Test.m_Input.m_apButtonNames[1] = "Join";
		Test.m_Input.m_aButtons[2] = true;
		Test.m_Input.m_apButtonNames[2] = "Spectate";
		Test.m_Input.m_SeatTogglesEnabled = true;
		for(int Seat = 0; Seat < 3; Seat++)
			Test.m_Input.m_aSeatToggleVisible[Seat] = true;
		const CProjection Projection = BuildLobbyProjection(Test.m_Input);

		EXPECT_EQ(CountRole(Projection, EVisualRole::LOBBY_AVATAR), 3) << "a full lobby must not cost a seat avatar";
		EXPECT_EQ(CountSeatToggles(Projection), 3);
		EXPECT_EQ(CountRole(Projection, EVisualRole::BUTTON), 5) << "JOIN, SPECTATE and the three switches";
		ExpectChatHeadsFree(Projection, Test.m_Input.m_aVisualId, Viewer, "lobby at peer budget");
		for(const CVisualTee &Tee : Projection.m_Tees)
			EXPECT_FALSE(aOccupied[Tee.m_Id]) << "a lobby object took the id of a visible peer";
		for(int Head = 0; Head < CVisualId::CHAT_HEADS; Head++)
			EXPECT_FALSE(aOccupied[Test.m_Input.m_aVisualId[CVisualId::ChatHead(Head)]]) << "a chat head took the id of a visible peer";
	}
}

// The per-view allowed slot sets must keep their exact counts, call out no slot
// of another view, and leave unused table slots unassigned so they do not spend
// client ids that belong to real players in the scoreboard.
TEST(DouDizhuPresentation, AllowedVisualSlotsMatchEachView)
{
	const auto CountAllowed = [](const bool *pAllowed) {
		int Count = 0;
		for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
			Count += pAllowed[Slot] ? 1 : 0;
		return Count;
	};
	// Seated view: own hand, played, 4 buttons, hint, bottom, 2 seat labels, own
	// label, table leave, 2 opponent avatars, 4 chat heads, 6 spectator slots,
	// delegate button, 2 item wheel options, 2 x 20 opponent backs = 107 slots
	// (with 3 seats).
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SEATED, 0, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 107);
		EXPECT_TRUE(aAllowed[CVisualId::OwnCard(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::DelegateButton()]);
		EXPECT_TRUE(aAllowed[CVisualId::ItemWheelOption(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::ItemWheelOption(1)]);
		EXPECT_FALSE(aAllowed[CVisualId::Avatar(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::Avatar(1)]);
		EXPECT_TRUE(aAllowed[CVisualId::Avatar(2)]);
		EXPECT_FALSE(aAllowed[CVisualId::OpponentBack(0, 1)]);
		EXPECT_TRUE(aAllowed[CVisualId::OpponentBack(1, 0)]);
		EXPECT_TRUE(aAllowed[CVisualId::OpponentBack(2, MAX_OPPONENT_BACKS - 1)]);
	}
	// Spectator view: played, 1 button, bottom, 3 labels, 3 avatars, 4 chat, 6
	// watcher slots, 2 item wheel options, 3 x 20 backs = 102 slots.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SPECTATOR, -1, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 102);
		EXPECT_FALSE(aAllowed[CVisualId::OwnCard(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::Avatar(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::OpponentBack(0, 0)]);
		EXPECT_TRUE(aAllowed[CVisualId::ItemWheelOption(0)]);
		EXPECT_TRUE(aAllowed[CVisualId::ItemWheelOption(1)]);
	}
	// Lobby: 3 avatars, 2 buttons, 3 toggles, 4 chat heads = 12.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::LOBBY, -1, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 12);
	}
	// Resource: 84 grid entries + 3 hints + 1 button + 4 chat heads = 92.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::RESOURCE, -1, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 92);
	}
	// Verification: 8 candidates + 4 code cards + 1 button + 4 text lines + 4 chat = 21.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::VERIFICATION, -1, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 21);
	}
	// Language: 2 options + 4 chat = 6.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::LANGUAGE, -1, 3, aAllowed);
		EXPECT_EQ(CountAllowed(aAllowed), 6);
	}
	// BuildVisualIdMapForSlots sets every unused slot to -1 and anchors kept
	// slots to the top of the free id pool in draw order: People (Avatar and
	// Spectator) < Tail (OpponentBack) < UI head slots.
	{
		bool aReserved[MAX_CLIENTS] = {};
		aReserved[0] = true;
		aReserved[1] = true;
		aReserved[2] = true;
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SEATED, 0, 3, aAllowed);
		int aMap[CVisualId::COUNT] = {};
		BuildVisualIdMapForSlots(aReserved, aAllowed, 0, aMap, ViewProjectsPeople(EVisualView::SEATED));
		for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
		{
			if(!aAllowed[Slot])
				EXPECT_EQ(aMap[Slot], -1) << "unused slot " << Slot << " kept an id";
			else
				EXPECT_GE(aMap[Slot], 0) << "allowed slot " << Slot << " lost its id";
		}
		// With 3 reserved ids (0..2) and 125 free ids, the 107 seated slots
		// split into 8 people slots (21..28), 40 opponent-back tail slots
		// (29..68) and 59 UI head slots incl. standalone delegate button and
		// the two item wheel options (69..127).
		EXPECT_EQ(aMap[CVisualId::DelegateButton()], MAX_CLIENTS - 1);
		EXPECT_EQ(aMap[CVisualId::OwnCard(0)], MAX_CLIENTS - 59);
		EXPECT_EQ(aMap[CVisualId::OwnCard(1)], MAX_CLIENTS - 58);
		EXPECT_EQ(aMap[CVisualId::OpponentBack(1, 0)], MAX_CLIENTS - 99);
		EXPECT_EQ(aMap[CVisualId::Avatar(1)], MAX_CLIENTS - 107);
		EXPECT_EQ(aMap[CVisualId::Avatar(2)], MAX_CLIENTS - 106);
		EXPECT_EQ(aMap[CVisualId::Spectator(0)], MAX_CLIENTS - 105);
		EXPECT_LT(aMap[CVisualId::Avatar(1)], aMap[CVisualId::Avatar(2)]);
		EXPECT_LT(aMap[CVisualId::Avatar(2)], aMap[CVisualId::Spectator(0)]);
		EXPECT_LT(aMap[CVisualId::Spectator(0)], aMap[CVisualId::Spectator(CVisualId::SPECTATOR_SLOTS - 1)]);
		EXPECT_LT(aMap[CVisualId::Spectator(CVisualId::SPECTATOR_SLOTS - 1)], aMap[CVisualId::OpponentBack(1, 0)]);
		EXPECT_LT(aMap[CVisualId::OpponentBack(1, 0)], aMap[CVisualId::OpponentBack(1, 1)]);
		EXPECT_LT(aMap[CVisualId::OpponentBack(2, MAX_OPPONENT_BACKS - 1)], aMap[CVisualId::OwnCard(0)]);
		EXPECT_LT(aMap[CVisualId::OwnCard(0)], aMap[CVisualId::OwnCard(1)]);
		EXPECT_LT(aMap[CVisualId::OwnCard(CVisualId::OWN_CARDS - 1)], aMap[CVisualId::PlayedCard(0)]);
		EXPECT_LT(aMap[CVisualId::PlayedCard(CVisualId::PLAYED_CARDS - 1)], aMap[CVisualId::Button(0)]);
		EXPECT_LT(aMap[CVisualId::Button(CVisualId::BUTTONS - 1)], aMap[CVisualId::ItemWheelOption(0)]);
		EXPECT_LT(aMap[CVisualId::ItemWheelOption(0)], aMap[CVisualId::ItemWheelOption(1)]);
		EXPECT_LT(aMap[CVisualId::ItemWheelOption(1)], aMap[CVisualId::DelegateButton()]);
	}
	// RESOURCE borrows Avatar/Spectator slots for its grid and must keep them in
	// the head tier above OpponentBack tail slots.
	{
		bool aReserved[MAX_CLIENTS] = {};
		aReserved[0] = true;
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::RESOURCE, -1, 3, aAllowed);
		int aMap[CVisualId::COUNT] = {};
		BuildVisualIdMapForSlots(aReserved, aAllowed, 0, aMap, ViewProjectsPeople(EVisualView::RESOURCE));
		EXPECT_GT(aMap[CVisualId::Avatar(0)], aMap[CVisualId::OpponentBack(0, 0)]);
		EXPECT_GT(aMap[CVisualId::Spectator(0)], aMap[CVisualId::OpponentBack(0, 0)]);
	}
}

// The chat stand-ins carry the identity of a queued line, so they have to be free
// in every view the controller can build. A reused id is not a cosmetic problem:
// the projection would snap two objects of the same type under one id, the server
// would add both to the snapshot CRC while the client keeps a single object per
// (type, id) when it applies a delta, and the client would then reject the whole
// snapshot. The resource room is the risky one, because it borrows table slots for
// its 80 entries while a system whisper is already queued for the viewer.
TEST(DouDizhuPresentation, ChatHeadSlotsAvoidEveryProjectedView)
{
	// The entry language selection room: two countryball options.
	{
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[1] = aOccupied[4] = true;
		CProjectionInput Input;
		BuildVisualIdMap(aOccupied, 4, Input.m_aVisualId);
		Input.m_ViewerClientId = 4;
		Input.m_SeatCount = 3;
		Input.m_LanguageRoomVisible = true;
		const CProjection Projection = BuildLanguageProjection(Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::LANGUAGE_OPTION), 2);
		ExpectChatHeadsFree(Projection, Input.m_aVisualId, 4, "language room");
	}

	// The resource room, fully revealed: 80 entries, three hints, the LOAD button.
	{
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[1] = aOccupied[4] = true;
		CProjectionInput Input;
		BuildVisualIdMap(aOccupied, 4, Input.m_aVisualId);
		Input.m_ViewerClientId = 4;
		Input.m_SeatCount = 3;
		Input.m_ResourceVisible = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_ResourceSettled = RESOURCE_LANGUAGE_SKIN_COUNT;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Load";
		const CProjection Projection = BuildResourceProjection(Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_LANGUAGE_SKIN_COUNT);
		ExpectChatHeadsFree(Projection, Input.m_aVisualId, 4, "resource room");
	}

	// The verification room: eight candidates, four code cards, CONFIRM and the
	// four prompt objects.
	{
		CVerificationRoom Room;
		ASSERT_TRUE(Room.Begin(0, s_aSeed));
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = true;
		CProjectionInput Input;
		BuildVisualIdMap(aOccupied, 0, Input.m_aVisualId);
		Input.m_ViewerClientId = 0;
		Input.m_SeatCount = 3;
		Input.m_pVerification = &Room.Challenge(0);
		Input.m_VerificationVisible = true;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Confirm";
		const CProjection Projection = BuildVerificationProjection(Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::CODE_CARD), VERIFICATION_CODE_LENGTH);
		ExpectChatHeadsFree(Projection, Input.m_aVisualId, 0, "verification room");
	}

	// The lobby: three seat avatars, JOIN, SPECTATE and the three AI switches.
	{
		CTableSession Session;
		ASSERT_TRUE(Session.Init(FastConfig(), s_aSeed));
		CVisualIdentity aIdentity[MAX_SEATS];
		for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
		{
			aIdentity[Seat].m_Valid = true;
			str_format(aIdentity[Seat].m_aName, sizeof(aIdentity[Seat].m_aName), "player-%d", Seat);
			str_copy(aIdentity[Seat].m_aSkin, "default", sizeof(aIdentity[Seat].m_aSkin));
		}
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = true;
		CTestInput Test;
		BuildVisualIdMap(aOccupied, 0, Test.m_Input.m_aVisualId);
		Test.m_Input.m_ViewerClientId = 0;
		Test.m_Input.m_SeatCount = Session.SeatCount();
		Test.m_Input.m_pSeatIdentity = aIdentity;
		Test.m_Input.m_aButtons[1] = true;
		Test.m_Input.m_apButtonNames[1] = "Join";
		Test.m_Input.m_aButtons[2] = true;
		Test.m_Input.m_apButtonNames[2] = "Spectate";
		Test.m_Input.m_SeatTogglesEnabled = true;
		for(int Seat = 0; Seat < Session.SeatCount(); Seat++)
			Test.m_Input.m_aSeatToggleVisible[Seat] = true;
		const CProjection Projection = BuildLobbyProjection(Test.m_Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::LOBBY_AVATAR), Session.SeatCount());
		ASSERT_EQ(CountSeatToggles(Projection), Session.SeatCount());
		ExpectChatHeadsFree(Projection, Test.m_Input.m_aVisualId, 0, "lobby");
	}

	// The seated view during a hand: own hand as faces, the played cards, the
	// bottom cards, the two seat labels, the four phase buttons and LEAVE.
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	// One played card has to exist, because its slot is the one a verification
	// code card borrows and the one that collided with the author id before.
	const int LeadSeat = Session.ActingSeat();
	ASSERT_GE(LeadSeat, 0);
	{
		std::vector<CCard> Play{Session.Seat(LeadSeat).m_Hand.front()};
		char aError[128] = "";
		ASSERT_TRUE(Session.Play(LeadSeat, Play, aError, sizeof(aError))) << aError;
	}
	const int ViewerSeat = Session.ActingSeat();
	ASSERT_GE(ViewerSeat, 0);
	{
		CTestInput Test;
		Test.SyncWithSession(Session);
		Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;
		Test.m_Input.m_ViewerActs = true;
		Test.m_Input.m_TableLeaveEnabled = true;
		for(int Button = 0; Button < 4; Button++)
		{
			Test.m_Input.m_aButtons[Button] = true;
			Test.m_Input.m_apButtonNames[Button] = Button == 1 ? "Play" : "Pass";
		}
		const CProjection Projection = BuildProjection(Session, ViewerSeat, Test.m_Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::AVATAR), 3);
		ASSERT_GT(CountRole(Projection, EVisualRole::CARD_FACE), 0);
		ASSERT_GT(CountRole(Projection, EVisualRole::PLAYED_CARD), 0);
		ExpectChatHeadsFree(Projection, Test.m_Input.m_aVisualId, 0, "seated table");
	}

	// The spectator view of the same hand: every seat as a fan of backs, the
	// bottom cards and the watcher ring with its overflow indicator.
	{
		CTestInput Test = MakeSpectatorInput(CVisualId::SPECTATORS_SHOWN + 1);
		FillSpectator(Test, CVisualId::SPECTATORS_SHOWN + 1);
		Test.SyncWithSession(Session);
		Test.m_Input.m_VisibleHandCards = 0;
		const CProjection Projection = BuildProjection(Session, -1, Test.m_Input);
		EXPECT_TRUE(Projection.m_PublicOnly);
		ASSERT_EQ(static_cast<int>(SpectatorTees(Projection).size()), CVisualId::SPECTATORS_SHOWN + 1);
		ExpectChatHeadsFree(Projection, Test.m_Input.m_aVisualId, 0, "spectator table");
	}
}

const CVisualTee *FindRoleTee(const CProjection &Projection, EVisualRole Role, int Seat)
{
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		if(Tee.m_Role == Role && Tee.m_Seat == Seat)
			return &Tee;
	}
	return nullptr;
}

// The bean total of a player outlives the table, so the avatar shows it instead
// of the running score of the current table. The client field is limited, which
// is why an out of range total is clamped; `/points` still reports the exact
// value.
TEST(DouDizhuPresentation, AvatarsShowThePersistentTotalClampedToTheDisplayRange)
{
	const int64_t aPoints[MAX_SEATS] = {123, -7, 999999, 0};
	CTestInput Test;
	Test.m_Input.m_SeatCount = 3;
	Test.m_Input.m_pSeatPoints = aPoints;

	// The lobby thumbnail is the view that exists before any hand, which is where
	// a stored total is the only score there is.
	const CProjection Lobby = BuildLobbyProjection(Test.m_Input);
	ASSERT_EQ(CountRole(Lobby, EVisualRole::LOBBY_AVATAR), 3);
	EXPECT_EQ(FindRoleTee(Lobby, EVisualRole::LOBBY_AVATAR, 0)->m_Score, 123);
	EXPECT_EQ(FindRoleTee(Lobby, EVisualRole::LOBBY_AVATAR, 1)->m_Score, -7)
		<< "a negative total is legal and stays visible";
	EXPECT_EQ(FindRoleTee(Lobby, EVisualRole::LOBBY_AVATAR, 2)->m_Score, POINTS_DISPLAY_MAX)
		<< "a value the scoreboard cannot hold is clamped for the display only";
}

// A continuous table aim point mapped through the seat triangle: vertices stay
// fixed, the centroid is fixed, the affine map is invertible and composes, and
// both seated avatars and spectator gazes follow the same interpolation.
TEST(DouDizhuPresentation, TriangleAimMappingInterpolatesSeatedAndSpectatorGaze)
{
	const int aViewers[] = {-1, 0, 1, 2};
	const auto Close = [](float Left, float Right) { return std::fabs(Left - Right) <= 1.0e-3f; };

	// Seat vertices map to themselves in every frame pair.
	for(const int SourceViewer : aViewers)
	{
		for(const int DestViewer : aViewers)
		{
			for(const int Seat : {0, 1, 2})
			{
				const int Relative = RelativeSeat(Seat, SourceViewer, 3);
				float SeatX = 0.0f, SeatY = 0.0f;
				CLayout::SeatOffset(Relative, &SeatX, &SeatY);
				float OutX = 0.0f, OutY = 0.0f;
				MapTablePoint(SeatX, SeatY, SourceViewer, DestViewer, 3, &OutX, &OutY);
				float ExpectedX = 0.0f, ExpectedY = 0.0f;
				CLayout::SeatOffset(RelativeSeat(Seat, DestViewer, 3), &ExpectedX, &ExpectedY);
				EXPECT_NEAR(OutX, ExpectedX, 1.0e-3f) << SourceViewer << "->" << DestViewer << " seat " << Seat;
				EXPECT_NEAR(OutY, ExpectedY, 1.0e-3f) << SourceViewer << "->" << DestViewer << " seat " << Seat;
			}
		}
	}

	// The centroid of the seat triangle is fixed by every mapping.
	float C0x = 0.0f, C0y = 0.0f, C1x = 0.0f, C1y = 0.0f, C2x = 0.0f, C2y = 0.0f;
	CLayout::SeatOffset(0, &C0x, &C0y);
	CLayout::SeatOffset(1, &C1x, &C1y);
	CLayout::SeatOffset(2, &C2x, &C2y);
	const float CentroidX = (C0x + C1x + C2x) / 3.0f;
	const float CentroidY = (C0y + C1y + C2y) / 3.0f;
	for(const int SourceViewer : aViewers)
	{
		for(const int DestViewer : aViewers)
		{
			float OutX = 0.0f, OutY = 0.0f;
			MapTablePoint(CentroidX, CentroidY, SourceViewer, DestViewer, 3, &OutX, &OutY);
			EXPECT_NEAR(OutX, CentroidX, 1.0e-3f);
			EXPECT_NEAR(OutY, CentroidY, 1.0e-3f);
		}
	}

	// Invertibility and composition on edge midpoints and off-table points.
	const float aPoints[][2] = {
		{0.0f, CLayout::OTHER_Y},
		{0.0f, -450.0f},
		{420.0f, -100.0f},
		{-420.0f, 120.0f},
		{0.0f, 320.0f},
	};
	for(const int SourceViewer : aViewers)
	{
		for(const int MidViewer : aViewers)
		{
			for(const auto &Point : aPoints)
			{
				float MappedX = 0.0f, MappedY = 0.0f, BackX = 0.0f, BackY = 0.0f;
				MapTablePoint(Point[0], Point[1], SourceViewer, MidViewer, 3, &MappedX, &MappedY);
				MapTablePoint(MappedX, MappedY, MidViewer, SourceViewer, 3, &BackX, &BackY);
				EXPECT_TRUE(Close(BackX, Point[0]) && Close(BackY, Point[1]))
					<< "invertibility failed " << SourceViewer << "->" << MidViewer << " (" << Point[0] << "," << Point[1] << ")";
				for(const int DestViewer : aViewers)
				{
					float ComposedX = 0.0f, ComposedY = 0.0f, DirectX = 0.0f, DirectY = 0.0f;
					MapTablePoint(MappedX, MappedY, MidViewer, DestViewer, 3, &ComposedX, &ComposedY);
					MapTablePoint(Point[0], Point[1], SourceViewer, DestViewer, 3, &DirectX, &DirectY);
					EXPECT_TRUE(Close(ComposedX, DirectX) && Close(ComposedY, DirectY))
						<< "composition failed " << SourceViewer << "->" << MidViewer << "->" << DestViewer;
				}
			}
		}
	}

	// SeatLookDirection: aiming at a seat reproduces LookDirection; the zero
	// vector falls back to (0, 1); continuous points normalize the mapped
	// difference from the seat's projected position.
	for(const int Viewer : aViewers)
	{
		for(const int Seat : {0, 1, 2})
		{
			for(const int LookSeat : {0, 1, 2})
			{
				if(LookSeat == Seat)
					continue;
				const int RelSeat = RelativeSeat(Seat, Viewer, 3);
				const int RelLook = RelativeSeat(LookSeat, Viewer, 3);
				float SeatX = 0.0f, SeatY = 0.0f, LookX = 0.0f, LookY = 0.0f;
				CLayout::SeatOffset(RelSeat, &SeatX, &SeatY);
				// The look target is expressed in the aiming seat's own relative frame.
				CLayout::SeatOffset(RelativeSeat(LookSeat, Seat, 3), &LookX, &LookY);
				float DirX = 0.0f, DirY = 0.0f, ExpectedX = 0.0f, ExpectedY = 0.0f;
				SeatLookDirection(Seat, LookX, LookY, Viewer, 3, &DirX, &DirY);
				LookDirection(RelSeat, RelLook, &ExpectedX, &ExpectedY);
				EXPECT_NEAR(DirX, ExpectedX, 1.0e-4f) << "viewer " << Viewer << " seat " << Seat << " look " << LookSeat;
				EXPECT_NEAR(DirY, ExpectedY, 1.0e-4f) << "viewer " << Viewer << " seat " << Seat << " look " << LookSeat;
			}
			float ZeroX = 5.0f, ZeroY = 5.0f;
			SeatLookDirection(Seat, 0.0f, 0.0f, Viewer, 3, &ZeroX, &ZeroY);
			EXPECT_FLOAT_EQ(ZeroX, 0.0f);
			EXPECT_FLOAT_EQ(ZeroY, 1.0f);
			const int Rel = RelativeSeat(Seat, Viewer, 3);
			float FromX = 0.0f, FromY = 0.0f;
			CLayout::SeatOffset(Rel, &FromX, &FromY);
			for(const auto &Point : aPoints)
			{
				float MappedX = 0.0f, MappedY = 0.0f;
				MapTablePoint(Point[0], Point[1], Seat, Viewer, 3, &MappedX, &MappedY);
				const float DX = MappedX - FromX, DY = MappedY - FromY;
				const float Len = std::sqrt(DX * DX + DY * DY);
				if(Len < 0.01f)
					continue;
				float DirX = 0.0f, DirY = 0.0f;
				SeatLookDirection(Seat, Point[0], Point[1], Viewer, 3, &DirX, &DirY);
				EXPECT_NEAR(DirX, DX / Len, 1.0e-4f) << "viewer " << Viewer << " seat " << Seat;
				EXPECT_NEAR(DirY, DY / Len, 1.0e-4f) << "viewer " << Viewer << " seat " << Seat;
			}
		}
	}

	// SpectatorLookPointDirection: aiming at a seat reproduces
	// SpectatorLookDirection; continuous points normalize the mapped difference
	// from the watcher's own arc slot.
	for(int Slot = 0; Slot < CVisualId::SPECTATOR_SLOTS; Slot++)
	{
		float FromX = 0.0f, FromY = 0.0f;
		CLayout::SpectatorOffset(Slot, &FromX, &FromY);
		for(const int Viewer : aViewers)
		{
			for(const int LookSeat : {0, 1, 2})
			{
				float ToX = 0.0f, ToY = 0.0f;
				CLayout::SeatOffset(LookSeat, &ToX, &ToY);
				float DirX = 0.0f, DirY = 0.0f, ExpectedX = 0.0f, ExpectedY = 0.0f;
				SpectatorLookPointDirection(Slot, ToX, ToY, Viewer, 3, &DirX, &DirY);
				SpectatorLookDirection(Slot, LookSeat, Viewer, 3, &ExpectedX, &ExpectedY);
				EXPECT_NEAR(DirX, ExpectedX, 1.0e-4f) << "slot " << Slot << " viewer " << Viewer << " seat " << LookSeat;
				EXPECT_NEAR(DirY, ExpectedY, 1.0e-4f) << "slot " << Slot << " viewer " << Viewer << " seat " << LookSeat;
			}
			for(const auto &Point : aPoints)
			{
				float MappedX = 0.0f, MappedY = 0.0f;
				MapTablePoint(Point[0], Point[1], -1, Viewer, 3, &MappedX, &MappedY);
				const float DX = MappedX - FromX, DY = MappedY - FromY;
				const float Len = std::sqrt(DX * DX + DY * DY);
				if(Len < 0.01f)
					continue;
				float DirX = 0.0f, DirY = 0.0f;
				SpectatorLookPointDirection(Slot, Point[0], Point[1], Viewer, 3, &DirX, &DirY);
				EXPECT_NEAR(DirX, DX / Len, 1.0e-4f) << "slot " << Slot << " viewer " << Viewer;
				EXPECT_NEAR(DirY, DY / Len, 1.0e-4f) << "slot " << Slot << " viewer " << Viewer;
			}
		}
	}

	// BuildProjection integration: a continuous off-seat look target on seat 1
	// and a continuous spectator look point both reach the emitted tees.
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	for(const int Viewer : aViewers)
	{
		CSeatLookTarget aTargets[MAX_SEATS];
		aTargets[1].m_Valid = true;
		aTargets[1].m_X = 0.0f;
		aTargets[1].m_Y = CLayout::OTHER_Y;
		CTestInput Test = MakeSpectatorInput(1);
		Test.SyncWithSession(Session);
		Test.m_Input.m_pLookTarget = aTargets;
		Test.m_Input.m_aSpectators[0].m_HasLookPoint = true;
		Test.m_Input.m_aSpectators[0].m_LookX = 0.0f;
		Test.m_Input.m_aSpectators[0].m_LookY = -420.0f;
		const CProjection Projection = BuildProjection(Session, Viewer, Test.m_Input);

		const CVisualTee *pAvatar = FindRoleTee(Projection, EVisualRole::AVATAR, 1);
		ASSERT_NE(pAvatar, nullptr) << "viewer " << Viewer;
		float ExpectedX = 0.0f, ExpectedY = 0.0f;
		SeatLookDirection(1, 0.0f, CLayout::OTHER_Y, Viewer, 3, &ExpectedX, &ExpectedY);
		EXPECT_NEAR(pAvatar->m_TargetX, ExpectedX, 1.0e-4f) << "viewer " << Viewer;
		EXPECT_NEAR(pAvatar->m_TargetY, ExpectedY, 1.0e-4f) << "viewer " << Viewer;

		const CVisualTee *pWatcher = FindRoleTee(Projection, EVisualRole::SPECTATOR_AVATAR, -1);
		ASSERT_NE(pWatcher, nullptr) << "viewer " << Viewer;
		SpectatorLookPointDirection(0, 0.0f, -420.0f, Viewer, 3, &ExpectedX, &ExpectedY);
		EXPECT_NEAR(pWatcher->m_TargetX, ExpectedX, 1.0e-4f) << "viewer " << Viewer;
		EXPECT_NEAR(pWatcher->m_TargetY, ExpectedY, 1.0e-4f) << "viewer " << Viewer;
	}
}

// Action button skins follow the viewer's language: English buttons use
// ddz1_button_<label>, Chinese buttons use ddz1_button_zh_<label>, every one is
// in the manifest and fits MAX_SKIN_LENGTH, and every button carries no name.
TEST(DouDizhuPresentation, ButtonSkinsFollowTheLanguage)
{
	static const char *const s_aLabels[] = {
		"ready", "bid1", "bid2", "bid3", "nobid", "rob", "norob", "show", "noshow", "double", "play", "pass",
		"ai", "human", "skins", "join", "exit", "load", "spectate", "leave", "verify", "confirm", "hint", "auto", "resume",
	};
	for(const char *pLabel : s_aLabels)
	{
		for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
		{
			char aSkin[MAX_SKIN_LENGTH] = "";
			FormatButtonSkinName(Language, pLabel, aSkin, sizeof(aSkin));
			EXPECT_LT(str_length(aSkin), MAX_SKIN_LENGTH) << aSkin;
			EXPECT_GE(ResourceSkinIndex(aSkin), 0) << aSkin;
		}
	}
	// Upper case labels are lowered like the controller does.
	{
		char aSkin[MAX_SKIN_LENGTH] = "";
		FormatButtonSkinName(ELanguage::EN, "NoBid", aSkin, sizeof(aSkin));
		EXPECT_STREQ(aSkin, "ddz1_button_nobid");
		FormatButtonSkinName(ELanguage::ZH, "NoBid", aSkin, sizeof(aSkin));
		EXPECT_STREQ(aSkin, "ddz1_button_zh_nobid");
	}

	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
		const auto ExpectNoButtonNames = [](const CProjection &Projection, const char *pStage) {
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role == EVisualRole::BUTTON)
				EXPECT_STREQ(Tee.m_aName, "") << pStage << ": button carries a name";
		}
	};

	for(const ELanguage Language : {ELanguage::EN, ELanguage::ZH})
	{
		const std::string Prefix = Language == ELanguage::ZH ? "ddz1_button_zh_" : "ddz1_button_";

		// Table view: phase buttons + table LEAVE + AI/human toggles.
		{
			CTestInput Test;
			Test.SyncWithSession(Session);
			Test.m_Input.m_TableLeaveEnabled = true;
			Test.m_Input.m_aButtons[0] = true;
			Test.m_Input.m_apButtonNames[0] = "Play";
			Test.m_Input.m_aButtons[1] = true;
			Test.m_Input.m_apButtonNames[1] = "Pass";
			Test.m_Input.m_SeatTogglesEnabled = true;
			Test.m_Input.m_aSeatToggleVisible[1] = true;
			Test.m_Input.m_aSeatToggleVisible[2] = true;
			Test.m_Input.m_aSeatBotChoices[1] = true;
			Test.m_Input.m_aSeatBotChoices[2] = false;
			Test.m_Input.m_Language = Language;
			const CProjection Projection = BuildProjection(Session, 0, Test.m_Input);
			ExpectNoButtonNames(Projection, "table");
			std::set<std::string> Skins;
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role == EVisualRole::BUTTON)
					Skins.insert(Tee.m_aSkin);
			}
			EXPECT_EQ(Skins.count(Prefix + "play"), 1u) << "language " << static_cast<int>(Language);
			EXPECT_EQ(Skins.count(Prefix + "pass"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "leave"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "ai"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "human"), 1u);
			EXPECT_EQ(Skins.size(), 5u);
		}

		// Spectator view: LEAVE.
		{
			CTestInput Test = MakeSpectatorInput(0);
			Test.m_Input.m_Language = Language;
			const CProjection Projection = BuildProjection(Session, -1, Test.m_Input);
			ExpectNoButtonNames(Projection, "spectator");
			int Buttons = 0;
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role != EVisualRole::BUTTON)
					continue;
				EXPECT_STREQ(Tee.m_aSkin, (Prefix + "leave").c_str());
				Buttons++;
			}
			EXPECT_EQ(Buttons, 1);
		}

		// Lobby view: JOIN, SPECTATE and the three AI/human toggles.
		{
			CTestInput Test;
			Test.SyncWithSession(Session);
			Test.m_Input.m_aButtons[1] = true;
			Test.m_Input.m_apButtonNames[1] = "Join";
			Test.m_Input.m_aButtons[2] = true;
			Test.m_Input.m_apButtonNames[2] = "Spectate";
			Test.m_Input.m_SeatTogglesEnabled = true;
			for(int Seat = 0; Seat < 3; Seat++)
				Test.m_Input.m_aSeatToggleVisible[Seat] = true;
			Test.m_Input.m_aSeatBotChoices[0] = true;
			Test.m_Input.m_aSeatBotChoices[1] = false;
			Test.m_Input.m_aSeatBotChoices[2] = true;
			Test.m_Input.m_Language = Language;
			const CProjection Projection = BuildLobbyProjection(Test.m_Input);
			ExpectNoButtonNames(Projection, "lobby");
			std::set<std::string> Skins;
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role == EVisualRole::BUTTON)
					Skins.insert(Tee.m_aSkin);
			}
			EXPECT_EQ(Skins.count(Prefix + "join"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "spectate"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "ai"), 1u);
			EXPECT_EQ(Skins.count(Prefix + "human"), 1u);
			EXPECT_EQ(Skins.size(), 4u);
		}

		// Resource room: LOAD and VERIFY.
		for(const char *pLabel : {"Load", "Verify"})
		{
			CProjectionInput Input = ResourceInput(5);
			Input.m_apButtonNames[1] = pLabel;
			Input.m_Language = Language;
			const CProjection Projection = BuildResourceProjection(Input);
			ExpectNoButtonNames(Projection, "resource");
			int Buttons = 0;
			for(const CVisualTee &Tee : Projection.m_Tees)
			{
				if(Tee.m_Role != EVisualRole::BUTTON)
					continue;
				const std::string Expected = Prefix + (pLabel[0] == 'L' ? "load" : "verify");
				EXPECT_STREQ(Tee.m_aSkin, Expected.c_str());
				Buttons++;
			}
			EXPECT_EQ(Buttons, 1);
		}
	}
}

// Entry language selection room: two countryball options, left China ball
// labelled 中文 (Chinese) and right USA ball labelled English (English), both
// clickable inside the aiming radius, unique slots/ids, names within the 15 byte
// name field limit, and the fifth region anchor in regions.h.
TEST(DouDizhuPresentation, LanguageRoomProjectsChinaAndUsaOptionsAndHitTestsThem)
{
	EXPECT_STREQ(RegionName(ERegion::LANGUAGE), "language");
	EXPECT_FLOAT_EQ(RegionOrigin(ERegion::LANGUAGE).x, 17920.0f);
	EXPECT_FLOAT_EQ(RegionOrigin(ERegion::LANGUAGE).y, 1024.0f);
	EXPECT_EQ(LanguageOptionValue(0), ELanguage::ZH);
	EXPECT_EQ(LanguageOptionValue(1), ELanguage::EN);
	EXPECT_STREQ(LanguageOptionSkin(0), "china");
	EXPECT_STREQ(LanguageOptionSkin(1), "united_states");
	EXPECT_STREQ(LanguageOptionSkin(-1), "");
	EXPECT_STREQ(LanguageOptionSkin(2), "");
	EXPECT_STREQ(LanguageOptionName(0), "中文");
	EXPECT_STREQ(LanguageOptionName(1), "English");
	EXPECT_STREQ(LanguageOptionName(-1), "");
	EXPECT_STREQ(LanguageOptionName(2), "");
	EXPECT_TRUE(RoleShowsName(EVisualRole::LANGUAGE_OPTION));
	EXPECT_STREQ(VisualRoleName(EVisualRole::LANGUAGE_OPTION), "language-option");

	// Both names fit the 15 byte name field.
	for(int Index = 0; Index < CLayout::LANGUAGE_OPTIONS; Index++)
	{
		EXPECT_GT(std::strlen(LanguageOptionName(Index)), 0u) << Index;
		EXPECT_LE(std::strlen(LanguageOptionName(Index)), 15u) << "option " << Index;
	}

	// Left option on the left of the tee, right option on the right, both on the
	// centre height, inside the 360 unit aiming radius and far apart.
	float LeftX = 0.0f, LeftY = 0.0f, RightX = 0.0f, RightY = 0.0f;
	CLayout::LanguageOptionOffset(0, &LeftX, &LeftY);
	CLayout::LanguageOptionOffset(1, &RightX, &RightY);
	EXPECT_FLOAT_EQ(LeftX, -CLayout::LANGUAGE_OPTION_X);
	EXPECT_FLOAT_EQ(RightX, CLayout::LANGUAGE_OPTION_X);
	EXPECT_FLOAT_EQ(LeftY, CLayout::LANGUAGE_OPTION_Y);
	EXPECT_FLOAT_EQ(RightY, CLayout::LANGUAGE_OPTION_Y);
	EXPECT_LT(length(vec2(LeftX, LeftY)), 360.0f);
	EXPECT_LT(length(vec2(RightX, RightY)), 360.0f);
	EXPECT_GT(RightX - LeftX, 2.0f * CLayout::BUTTON_HIT_RADIUS);

	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[5] = true;
	CProjectionInput Input;
	BuildVisualIdMap(aOccupied, 5, Input.m_aVisualId);
	Input.m_ViewerClientId = 5;
	Input.m_SeatCount = 3;
	Input.m_LanguageRoomVisible = true;

	// Projection off when the flag is not set.
	{
		CProjectionInput Hidden = Input;
		Hidden.m_LanguageRoomVisible = false;
		EXPECT_EQ(BuildLanguageProjection(Hidden).m_Tees.size(), 0u);
		EXPECT_EQ(HitTestLanguageOption(Hidden, LeftX, LeftY), -1);
	}

	const CProjection Projection = BuildLanguageProjection(Input);
	ASSERT_EQ(CountRole(Projection, EVisualRole::LANGUAGE_OPTION), 2);
	ASSERT_EQ(Projection.m_Tees.size(), 2u);
	std::set<int> Ids, Slots;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		ASSERT_GE(Tee.m_CardIndex, 0);
		ASSERT_LT(Tee.m_CardIndex, CLayout::LANGUAGE_OPTIONS);
		EXPECT_TRUE(Ids.insert(Tee.m_Id).second);
		EXPECT_TRUE(Slots.insert(Tee.m_Slot).second);
		EXPECT_EQ(Tee.m_Slot, CVisualId::LanguageOption(Tee.m_CardIndex));
		EXPECT_EQ(Tee.m_Seat, -1);
		EXPECT_EQ(Tee.m_RelativeSeat, -1);
		EXPECT_GE(Tee.m_Id, 0);
		EXPECT_LT(Tee.m_Id, MAX_CLIENTS);
		EXPECT_STREQ(Tee.m_aSkin, LanguageOptionSkin(Tee.m_CardIndex));
		EXPECT_STREQ(Tee.m_aName, LanguageOptionName(Tee.m_CardIndex));
		EXPECT_EQ(Tee.m_Country, -1);
		EXPECT_EQ(Tee.m_UseCustomColor, 0);
		float ExpectX = 0.0f, ExpectY = 0.0f;
		CLayout::LanguageOptionOffset(Tee.m_CardIndex, &ExpectX, &ExpectY);
		EXPECT_FLOAT_EQ(Tee.m_X, ExpectX);
		EXPECT_FLOAT_EQ(Tee.m_Y, ExpectY);
		EXPECT_FLOAT_EQ(Tee.m_TargetX, 0.0f);
		EXPECT_FLOAT_EQ(Tee.m_TargetY, 1.0f);
	}
	// The hit test answers left/right at the option centres and nothing between.
	EXPECT_EQ(HitTestLanguageOption(Input, LeftX, LeftY), 0);
	EXPECT_EQ(HitTestLanguageOption(Input, RightX, RightY), 1);
	EXPECT_EQ(HitTestLanguageOption(Input, 0.0f, 0.0f), -1);
	EXPECT_EQ(HitTestLanguageOption(Input, LeftX + CLayout::BUTTON_HIT_RADIUS + 5.0f, LeftY), -1);
	EXPECT_EQ(HitTestLanguageOption(Input, 0.0f, 300.0f), -1);
}

// Seat avatars of the table and the lobby thumbnail carry the eye emote of the
// human holding the seat, so /emote and the reaction to an emoticon bubble are
// visible on projected players as well, not only on a mirrored spectator.
TEST(DouDizhuPresentation, SeatedAndLobbyAvatarsCarrySeatEyeEmotes)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));

	int aEmotes[MAX_SEATS] = {EMOTE_HAPPY, EMOTE_PAIN, EMOTE_BLINK, EMOTE_ANGRY};
	CTestInput Fixture;
	Fixture.SyncWithSession(Session);
	Fixture.m_Input.m_pSeatEmotes = aEmotes;

	// Seated viewer and spectator viewer both read the table avatars.
	for(const int Viewer : {0, -1})
	{
		const CProjection Projection = BuildProjection(Session, Viewer, Fixture.m_Input);
		int Avatars = 0;
		for(const CVisualTee &Tee : Projection.m_Tees)
		{
			if(Tee.m_Role == EVisualRole::AVATAR)
			{
				ASSERT_GE(Tee.m_Seat, 0);
				ASSERT_LT(Tee.m_Seat, MAX_SEATS);
				EXPECT_EQ(Tee.m_Emote, aEmotes[Tee.m_Seat]) << "viewer " << Viewer << " seat " << Tee.m_Seat;
				Avatars++;
				continue;
			}
			// Cards, buttons, labels and hints stay neutral.
			EXPECT_EQ(Tee.m_Emote, EMOTE_NORMAL) << "role " << VisualRoleName(Tee.m_Role);
		}
		EXPECT_EQ(Avatars, Session.SeatCount());
	}

	// The lobby thumbnail avatars copy the same field.
	CTestInput Lobby;
	Lobby.m_Input.m_SeatCount = Session.SeatCount();
	Lobby.m_Input.m_pSeatEmotes = aEmotes;
	const CProjection LobbyProjection = BuildLobbyProjection(Lobby.m_Input);
	int LobbyAvatars = 0;
	for(const CVisualTee &Tee : LobbyProjection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::LOBBY_AVATAR)
		{
			ASSERT_GE(Tee.m_Seat, 0);
			ASSERT_LT(Tee.m_Seat, MAX_SEATS);
			EXPECT_EQ(Tee.m_Emote, aEmotes[Tee.m_Seat]) << "lobby seat " << Tee.m_Seat;
			LobbyAvatars++;
			continue;
		}
		EXPECT_EQ(Tee.m_Emote, EMOTE_NORMAL) << "lobby role " << VisualRoleName(Tee.m_Role);
	}
	EXPECT_EQ(LobbyAvatars, Session.SeatCount());

	// Without the field every person stays neutral.
	for(const int Viewer : {0, -1})
	{
		CTestInput Neutral;
		Neutral.SyncWithSession(Session);
		const CProjection Projection = BuildProjection(Session, Viewer, Neutral.m_Input);
		for(const CVisualTee &Tee : Projection.m_Tees)
			EXPECT_EQ(Tee.m_Emote, EMOTE_NORMAL) << "role " << VisualRoleName(Tee.m_Role);
	}
	CTestInput LobbyNeutral;
	LobbyNeutral.m_Input.m_SeatCount = Session.SeatCount();
	for(const CVisualTee &Tee : BuildLobbyProjection(LobbyNeutral.m_Input).m_Tees)
		EXPECT_EQ(Tee.m_Emote, EMOTE_NORMAL) << "lobby role " << VisualRoleName(Tee.m_Role);
}

// Emoticon bubbles follow the projected avatar that represents the speaker in
// each receiver's snapshot. A spectator's own echo lands on their visible arc
// avatar instead of the invisible transparent tee at the table centre; seated
// players, spectators and lobby watchers receive seat bubbles on the projected
// seat avatars; a sixth spectator beyond the listed five is dropped.
TEST(DouDizhuPresentation, EmoticonRoutesCoverSpectatorsSeatedAndLobbyViews)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int SeatCount = Session.SeatCount();

	// Human seats held by clients 0, 1 and 2.
	int aSeatClients[MAX_SEATS] = {-1, -1, -1, -1};
	for(int Seat = 0; Seat < SeatCount; Seat++)
		aSeatClients[Seat] = Seat;

	// Six spectators: clients 10..15. Only the first five are listed.
	CTestInput SpectatorTest = MakeSpectatorInput(SeatCount + 0);
	for(int Seat = 0; Seat < SeatCount; Seat++)
		SpectatorTest.m_Input.m_aAvatarId[Seat] = SpectatorTest.m_Input.m_aVisualId[CVisualId::Avatar(Seat)];
	FillSpectator(SpectatorTest, CVisualId::SPECTATORS_SHOWN);
	SpectatorTest.m_Input.m_SpectatorCount = CVisualId::SPECTATORS_SHOWN + 1;
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		SpectatorTest.m_Input.m_aSpectators[Index].m_ClientId = 10 + Index;
	// The overflow indicator is appended by the builder from the total count.
	SpectatorTest.m_Input.m_SpectatorView = true;
	const CProjection SpectatorProjection = BuildProjection(Session, -1, SpectatorTest.m_Input);

	CEmoticonRoutes SpectatorRoutes;
	CaptureEmoticonRoutes(SpectatorProjection, SpectatorTest.m_Input, aSeatClients, SeatCount, 100, &SpectatorRoutes);
	EXPECT_EQ(SpectatorRoutes.m_SpectatorTick, 100);
	EXPECT_EQ(SpectatorRoutes.m_SeatTick, 100);

	// Find the visual ids the spectator projection actually uses.
	std::map<int, int> SpectatorIds;
	for(const CVisualTee &Tee : SpectatorProjection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::SPECTATOR_AVATAR)
		{
			if(Tee.m_CardIndex == CVisualId::SPECTATOR_OVERFLOW)
				continue;
			ASSERT_GE(Tee.m_CardIndex, 0);
			ASSERT_LT(Tee.m_CardIndex, CVisualId::SPECTATORS_SHOWN);
			SpectatorIds[SpectatorTest.m_Input.m_aSpectators[Tee.m_CardIndex].m_ClientId] = Tee.m_Id;
		}
	}
	ASSERT_EQ(SpectatorIds.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN));

	// A spectator's own echo: routed to its own mirrored arc avatar, not stock
	// (the stock path would draw over the transparent tee at the table centre).
	{
		const CEmoticonRouteResult Self = ResolveEmoticonRoute(11, true, false, 11, true, true, false, SpectatorRoutes);
		EXPECT_EQ(Self.m_Action, EEmoticonRouteAction::PROJECTED);
		EXPECT_EQ(Self.m_VisualId, SpectatorIds[11]);
		EXPECT_NE(Self.m_VisualId, 11);
	}
	// Spectator to another spectator and to a seated player.
	for(const int Receiver : {10, 12, 0, 1, 2})
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(11, true, false, Receiver, true, true, false, SpectatorRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::PROJECTED) << "receiver " << Receiver;
		EXPECT_EQ(Result.m_VisualId, SpectatorIds[11]) << "receiver " << Receiver;
	}
	// A spectator is not present in lobby or resource views.
	for(const bool SeesSpectators : {false})
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(11, true, false, 3, SeesSpectators, false, false, SpectatorRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::DROP);
		EXPECT_FALSE(Result.m_Overflow);
	}
	// The sixth spectator (15) is not among the listed five: overflow drop, and
	// the overflow indicator id is never a source.
	{
		const CEmoticonRouteResult Overflow = ResolveEmoticonRoute(15, true, false, 11, true, true, false, SpectatorRoutes);
		EXPECT_EQ(Overflow.m_Action, EEmoticonRouteAction::DROP);
		EXPECT_TRUE(Overflow.m_Overflow);
		EXPECT_EQ(Overflow.m_VisualId, -1);
		for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
			EXPECT_NE(SpectatorRoutes.m_aSpectatorSource[Index], 15);
		// No seat route either.
		const CEmoticonRouteResult ToSeated = ResolveEmoticonRoute(15, true, false, 0, true, true, false, SpectatorRoutes);
		EXPECT_EQ(ToSeated.m_Action, EEmoticonRouteAction::DROP);
		EXPECT_TRUE(ToSeated.m_Overflow);
	}

	// Seated viewer (viewer seat 0): own echo keeps stock, opponents route to
	// the opponent avatar ids, spectators route to the same arc avatar ids.
	CTestInput SeatedTest;
	SeatedTest.SyncWithSession(Session);
	SeatedTest.m_Input.m_ViewerClientId = 0;
	for(int Seat = 0; Seat < SeatCount; Seat++)
	{
		if(Seat == 0)
			SeatedTest.m_Input.m_aAvatarId[0] = 0;
		else
			SeatedTest.m_Input.m_aAvatarId[RelativeSeat(Seat, 0, SeatCount)] = SeatedTest.m_Input.m_aVisualId[CVisualId::Avatar(Seat)];
	}
	// Fill the watcher row the same way as the spectator view.
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		SeatedTest.m_Input.m_aSpectators[Index] = SpectatorTest.m_Input.m_aSpectators[Index];
	SeatedTest.m_Input.m_SpectatorCount = SpectatorTest.m_Input.m_SpectatorCount;
	const CProjection SeatedProjection = BuildProjection(Session, 0, SeatedTest.m_Input);
	CEmoticonRoutes SeatedRoutes;
	CaptureEmoticonRoutes(SeatedProjection, SeatedTest.m_Input, aSeatClients, SeatCount, 200, &SeatedRoutes);
	EXPECT_EQ(SeatedRoutes.m_SpectatorTick, 200);
	EXPECT_EQ(SeatedRoutes.m_SeatTick, 200);

	std::map<int, int> SeatedSeatIds;
	std::map<int, int> SeatedSpectatorIds;
	for(const CVisualTee &Tee : SeatedProjection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::AVATAR && Tee.m_Seat >= 0)
			SeatedSeatIds[Tee.m_Seat] = Tee.m_Id;
		if(Tee.m_Role == EVisualRole::SPECTATOR_AVATAR && Tee.m_CardIndex >= 0 && Tee.m_CardIndex < CVisualId::SPECTATORS_SHOWN)
			SeatedSpectatorIds[SeatedTest.m_Input.m_aSpectators[Tee.m_CardIndex].m_ClientId] = Tee.m_Id;
	}
	EXPECT_EQ(SeatedSeatIds.size(), static_cast<size_t>(SeatCount));
	EXPECT_EQ(SeatedSpectatorIds.size(), static_cast<size_t>(CVisualId::SPECTATORS_SHOWN));

	// Seated player seeing own echo.
	EXPECT_EQ(ResolveEmoticonRoute(0, false, true, 0, true, true, true, SeatedRoutes).m_Action, EEmoticonRouteAction::STOCK);
	// Opponent seated players seen by viewer 0: routed to the projected
	// opponent avatar id (not their real client id).
	for(const int Sender : {1, 2})
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(Sender, false, true, 0, true, true, false, SeatedRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::PROJECTED) << "sender " << Sender;
		EXPECT_EQ(Result.m_VisualId, SeatedSeatIds[Sender]) << "sender " << Sender;
		EXPECT_NE(Result.m_VisualId, Sender);
	}
	// Seated player 0 seen by a spectator (viewer 0 keeps its own real id 0, so
	// the spectator's snapshot projects seat 0 as a reserved id).
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(0, false, true, 11, true, true, false, SpectatorRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::PROJECTED);
		EXPECT_EQ(Result.m_VisualId, SpectatorRoutes.m_aSeatVisualId[0]);
		EXPECT_NE(Result.m_VisualId, 0);
	}
	// A spectator seen by a seated player: routed to the arc avatar id.
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(11, true, false, 0, true, true, false, SeatedRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::PROJECTED);
		EXPECT_EQ(Result.m_VisualId, SeatedSpectatorIds[11]);
	}
	// A seated player has no seat avatar in the resource room.
	{
		const CEmoticonRoutes EmptyRoutes;
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(0, false, true, 4, false, false, false, EmptyRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::DROP);
	}

	// Lobby viewer (client 4): seat avatars are LOBBY_AVATAR objects.
	CTestInput LobbyTest;
	LobbyTest.m_Input.m_ViewerClientId = 4;
	LobbyTest.m_Input.m_SeatCount = SeatCount;
	LobbyTest.m_Input.m_LobbyVisible = true;
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[4] = true;
	BuildVisualIdMap(aOccupied, 4, LobbyTest.m_Input.m_aVisualId);
	const CProjection LobbyProjection = BuildLobbyProjection(LobbyTest.m_Input);
	CEmoticonRoutes LobbyRoutes;
	CaptureEmoticonRoutes(LobbyProjection, LobbyTest.m_Input, aSeatClients, SeatCount, 300, &LobbyRoutes);
	EXPECT_EQ(LobbyRoutes.m_SeatTick, 300);
	EXPECT_EQ(LobbyRoutes.m_SpectatorTick, -1);
	std::map<int, int> LobbySeatIds;
	for(const CVisualTee &Tee : LobbyProjection.m_Tees)
	{
		if(Tee.m_Role == EVisualRole::LOBBY_AVATAR && Tee.m_Seat >= 0)
			LobbySeatIds[Tee.m_Seat] = Tee.m_Id;
	}
	ASSERT_EQ(LobbySeatIds.size(), static_cast<size_t>(SeatCount));
	for(const int Sender : {0, 1, 2})
	{
		const CEmoticonRouteResult Result = ResolveEmoticonRoute(Sender, false, true, 4, false, true, false, LobbyRoutes);
		EXPECT_EQ(Result.m_Action, EEmoticonRouteAction::PROJECTED) << "sender " << Sender;
		EXPECT_EQ(Result.m_VisualId, LobbySeatIds[Sender]) << "sender " << Sender;
	}
	// A spectator is invisible from the lobby.
	EXPECT_EQ(ResolveEmoticonRoute(11, true, false, 4, false, true, false, LobbyRoutes).m_Action, EEmoticonRouteAction::DROP);

	// Bot seats have no human client and capture no human seat source, while still
	// capturing m_aSeatAvatarVisualId so server-driven bot seats can emit bubble
	// emoticons on seated, spectator and lobby snapshots.
	{
		int aBotSeatClients[MAX_SEATS] = {-1, -1, -1, -1};
		CEmoticonRoutes Routes;
		CaptureEmoticonRoutes(LobbyProjection, LobbyTest.m_Input, aBotSeatClients, SeatCount, 400, &Routes);
		EXPECT_EQ(Routes.m_SeatTick, -1);
		EXPECT_EQ(Routes.m_SeatAvatarTick, 400);
		EXPECT_EQ(ResolveEmoticonRoute(0, false, true, 4, false, true, false, Routes).m_Action, EEmoticonRouteAction::DROP);
		for(int Seat = 0; Seat < SeatCount; Seat++)
		{
			EXPECT_EQ(ResolveSeatEmoticonVisualId(Seat, true, Routes), LobbySeatIds[Seat]);
			EXPECT_EQ(ResolveSeatEmoticonVisualId(Seat, false, Routes), -1);
		}
		CEmoticonRoutes SeatedBotRoutes;
		CaptureEmoticonRoutes(SeatedProjection, SeatedTest.m_Input, aBotSeatClients, SeatCount, 410, &SeatedBotRoutes);
		EXPECT_EQ(SeatedBotRoutes.m_SeatTick, -1);
		EXPECT_EQ(SeatedBotRoutes.m_SeatAvatarTick, 410);
		for(int Seat = 1; Seat < SeatCount; Seat++)
			EXPECT_EQ(ResolveSeatEmoticonVisualId(Seat, true, SeatedBotRoutes), SeatedSeatIds[Seat]);
		CEmoticonRoutes SpecBotRoutes;
		CaptureEmoticonRoutes(SpectatorProjection, SpectatorTest.m_Input, aBotSeatClients, SeatCount, 420, &SpecBotRoutes);
		EXPECT_EQ(SpecBotRoutes.m_SeatTick, -1);
		EXPECT_EQ(SpecBotRoutes.m_SeatAvatarTick, 420);
		for(int Seat = 0; Seat < SeatCount; Seat++)
			EXPECT_EQ(ResolveSeatEmoticonVisualId(Seat, true, SpecBotRoutes), SpectatorRoutes.m_aSeatVisualId[Seat]);
	}

	// A peer of a walkable room: stock when the receiver snaps the real player,
	// drop when it does not.
	EXPECT_EQ(ResolveEmoticonRoute(20, false, false, 21, false, false, true, SpectatorRoutes).m_Action, EEmoticonRouteAction::STOCK);
	EXPECT_EQ(ResolveEmoticonRoute(20, false, false, 21, false, false, false, SpectatorRoutes).m_Action, EEmoticonRouteAction::DROP);

	// Invalid ids fall back to stock rather than indexing arrays.
	EXPECT_EQ(ResolveEmoticonRoute(-1, false, false, 0, true, true, false, SpectatorRoutes).m_Action, EEmoticonRouteAction::STOCK);
	EXPECT_EQ(ResolveEmoticonRoute(0, false, true, MAX_CLIENTS, true, true, false, SpectatorRoutes).m_Action, EEmoticonRouteAction::STOCK);
}

// Anchoring projected slots to the high end of the free id pool must keep every
// projection id identical when real players join or leave at low client ids
// (the range DDNet's CNetServer allocates from 0 upwards), while preserving
// strictly ascending draw order inside overlapping card fans.
TEST(DouDizhuPresentation, VisualIdMapStaysStableWhenPlayersJoinAndLeave)
{
	struct SViewCase
	{
		EVisualView m_View;
		int m_Viewer;
		int m_ViewerSeat;
		int m_LastJoinId;
		const char *m_pName;
	};
	const SViewCase aCases[] = {
		{EVisualView::SEATED, 0, 0, 20, "seated"},
		{EVisualView::SPECTATOR, 0, -1, 25, "spectator"},
		{EVisualView::LOBBY, 0, -1, 50, "lobby"},
		{EVisualView::RESOURCE, 0, -1, 35, "resource"},
		{EVisualView::VERIFICATION, 0, -1, 50, "verification"},
		{EVisualView::LANGUAGE, 0, -1, 50, "language"},
	};
	for(const SViewCase &Case : aCases)
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(Case.m_View, Case.m_ViewerSeat, 3, aAllowed);

		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[Case.m_Viewer] = true;
		int aBaseline[CVisualId::COUNT] = {};
		BuildVisualIdMapForSlots(aOccupied, aAllowed, Case.m_Viewer, aBaseline, ViewProjectsPeople(Case.m_View));

		// Players join one by one from id 0 upwards. No slot may move.
		int aMap[CVisualId::COUNT] = {};
		for(int Join = 0; Join <= Case.m_LastJoinId; Join++)
		{
			if(Join == Case.m_Viewer)
				continue;
			aOccupied[Join] = true;
			BuildVisualIdMapForSlots(aOccupied, aAllowed, Case.m_Viewer, aMap, ViewProjectsPeople(Case.m_View));
			for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
			{
				if(aBaseline[Slot] < 0)
					continue;
				EXPECT_EQ(aMap[Slot], aBaseline[Slot])
					<< Case.m_pName << ": slot " << Slot << " shifted when client " << Join << " joined";
			}
		}

		// Removing a low-id player who just left must not shift any slot either.
		for(int Leave = 1; Leave <= 5; Leave++)
		{
			if(Leave == Case.m_Viewer || Leave > Case.m_LastJoinId)
				continue;
			aOccupied[Leave] = false;
			BuildVisualIdMapForSlots(aOccupied, aAllowed, Case.m_Viewer, aMap, ViewProjectsPeople(Case.m_View));
			for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
			{
				if(aBaseline[Slot] < 0)
					continue;
				EXPECT_EQ(aMap[Slot], aBaseline[Slot])
					<< Case.m_pName << ": slot " << Slot << " shifted when client " << Leave << " left";
			}
			aOccupied[Leave] = true;
		}

		// Re-check ascending draw order inside every card fan / button row and
		// verify avatars/spectators stay behind cards and buttons.
		BuildVisualIdMapForSlots(aOccupied, aAllowed, Case.m_Viewer, aMap, ViewProjectsPeople(Case.m_View));
		if(Case.m_View == EVisualView::SEATED)
		{
			for(int Seat = 1; Seat < 3; Seat++)
				EXPECT_LT(aMap[CVisualId::Avatar(Seat)], aMap[CVisualId::OpponentBack(1, 0)]);
			for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
				EXPECT_LT(aMap[CVisualId::Spectator(Index)], aMap[CVisualId::OpponentBack(1, 0)]);
			EXPECT_LT(aMap[CVisualId::OpponentBack(1, 0)], aMap[CVisualId::OwnCard(0)]);
			EXPECT_LT(aMap[CVisualId::OwnCard(0)], aMap[CVisualId::PlayedCard(0)]);
			EXPECT_LT(aMap[CVisualId::PlayedCard(0)], aMap[CVisualId::Button(0)]);
			for(int Index = 0; Index + 1 < CVisualId::OWN_CARDS; Index++)
				EXPECT_LT(aMap[CVisualId::OwnCard(Index)], aMap[CVisualId::OwnCard(Index + 1)]);
			for(int Index = 0; Index + 1 < CVisualId::PLAYED_CARDS; Index++)
				EXPECT_LT(aMap[CVisualId::PlayedCard(Index)], aMap[CVisualId::PlayedCard(Index + 1)]);
			for(int Button = 0; Button + 1 < CVisualId::BUTTONS; Button++)
				EXPECT_LT(aMap[CVisualId::Button(Button)], aMap[CVisualId::Button(Button + 1)]);
			for(int Index = 0; Index + 1 < CVisualId::BOTTOM_CARDS; Index++)
				EXPECT_LT(aMap[CVisualId::BottomCard(Index)], aMap[CVisualId::BottomCard(Index + 1)]);
			for(int Index = 0; Index + 1 < CVisualId::SPECTATOR_SLOTS; Index++)
				EXPECT_LT(aMap[CVisualId::Spectator(Index)], aMap[CVisualId::Spectator(Index + 1)]);
			for(int Relative = 1; Relative < 3; Relative++)
				for(int Index = 0; Index + 1 < MAX_OPPONENT_BACKS; Index++)
					EXPECT_LT(aMap[CVisualId::OpponentBack(Relative, Index)],
						aMap[CVisualId::OpponentBack(Relative, Index + 1)]);
		}
		else if(Case.m_View == EVisualView::SPECTATOR)
		{
			for(int Seat = 0; Seat < 3; Seat++)
				EXPECT_LT(aMap[CVisualId::Avatar(Seat)], aMap[CVisualId::OpponentBack(0, 0)]);
			for(int Index = 0; Index < CVisualId::SPECTATOR_SLOTS; Index++)
				EXPECT_LT(aMap[CVisualId::Spectator(Index)], aMap[CVisualId::OpponentBack(0, 0)]);
			EXPECT_LT(aMap[CVisualId::OpponentBack(0, 0)], aMap[CVisualId::PlayedCard(0)]);
			EXPECT_LT(aMap[CVisualId::PlayedCard(0)], aMap[CVisualId::SpectatorLeaveButton()]);
			for(int Index = 0; Index + 1 < CVisualId::PLAYED_CARDS; Index++)
				EXPECT_LT(aMap[CVisualId::PlayedCard(Index)], aMap[CVisualId::PlayedCard(Index + 1)]);
			for(int Index = 0; Index + 1 < CVisualId::BOTTOM_CARDS; Index++)
				EXPECT_LT(aMap[CVisualId::BottomCard(Index)], aMap[CVisualId::BottomCard(Index + 1)]);
			for(int Index = 0; Index + 1 < CVisualId::SPECTATOR_SLOTS; Index++)
				EXPECT_LT(aMap[CVisualId::Spectator(Index)], aMap[CVisualId::Spectator(Index + 1)]);
			// The spectator view projects the full first opponent-back fan, so
			// OpponentBack(0, 0) is a card back and must remain below (0, 1).
			for(int Relative = 0; Relative < 3; Relative++)
				for(int Index = 0; Index + 1 < MAX_OPPONENT_BACKS; Index++)
					EXPECT_LT(aMap[CVisualId::OpponentBack(Relative, Index)],
						aMap[CVisualId::OpponentBack(Relative, Index + 1)]);
		}
		else if(Case.m_View == EVisualView::LOBBY)
		{
			for(int Seat = 0; Seat < 3; Seat++)
				EXPECT_LT(aMap[CVisualId::Avatar(Seat)], aMap[CVisualId::LobbyJoinButton()]);
			EXPECT_LT(aMap[CVisualId::LobbyJoinButton()], aMap[CVisualId::LobbySpectateButton()]);
			EXPECT_LT(aMap[CVisualId::LobbySpectateButton()], aMap[CVisualId::SeatToggle(1)]);
		}
	}

	// Crowded seated server (61 occupied ids): all UI head slots (interactive
	// objects plus delegate button) keep their exact baseline ids, people slots
	// stay assigned below every assigned opponent back and own card, and only
	// the opponent-back tail is truncated.
	{
		bool aAllowed[CVisualId::COUNT] = {};
		BuildAllowedVisualSlots(EVisualView::SEATED, 0, 3, aAllowed);
		bool aOccupied[MAX_CLIENTS] = {};
		aOccupied[0] = true;
		int aBaseline[CVisualId::COUNT] = {};
		BuildVisualIdMapForSlots(aOccupied, aAllowed, 0, aBaseline, ViewProjectsPeople(EVisualView::SEATED));
		for(int Join = 1; Join <= 60; Join++)
			aOccupied[Join] = true;
		int aMap[CVisualId::COUNT] = {};
		BuildVisualIdMapForSlots(aOccupied, aAllowed, 0, aMap, ViewProjectsPeople(EVisualView::SEATED));
		const auto IsPeopleSlot = [](int Slot) {
			return (Slot >= CVisualId::Avatar(0) && Slot < CVisualId::Avatar(CVisualId::AVATARS)) ||
				(Slot >= CVisualId::Spectator(0) && Slot < CVisualId::Spectator(CVisualId::SPECTATOR_SLOTS));
		};
		for(int Slot = 0; Slot < CVisualId::OpponentBack(0, 0); Slot++)
		{
			if(!aAllowed[Slot])
				continue;
			ASSERT_GE(aMap[Slot], 0) << "head slot " << Slot << " dropped when 60 players joined";
			EXPECT_FALSE(aOccupied[aMap[Slot]]) << "head slot " << Slot << " collided with occupied id";
			if(IsPeopleSlot(Slot))
			{
				EXPECT_LT(aMap[Slot], aMap[CVisualId::OwnCard(0)]);
				for(int Relative = 1; Relative < 3; Relative++)
				{
					for(int Index = 0; Index < MAX_OPPONENT_BACKS; Index++)
					{
						const int BackId = aMap[CVisualId::OpponentBack(Relative, Index)];
						if(BackId >= 0)
							EXPECT_LT(aMap[Slot], BackId);
					}
				}
			}
			else
			{
				EXPECT_EQ(aMap[Slot], aBaseline[Slot])
					<< "UI head slot " << Slot << " moved when 60 players joined";
			}
		}
		EXPECT_EQ(aMap[CVisualId::DelegateButton()], aBaseline[CVisualId::DelegateButton()]);
		EXPECT_LT(aMap[CVisualId::OpponentBack(2, MAX_OPPONENT_BACKS - 1)], 0);
	}
}

TEST(DouDizhuPresentation, ResetProjectionViewFlagsClearsStaleVerificationButtonPosition)
{
	CVerificationRoom Room;
	ASSERT_TRUE(Room.Begin(0, s_aSeed));

	CProjectionInput Input;
	Input.m_LanguageRoomVisible = true;
	Input.m_ResourceRoomVisible = true;
	Input.m_LobbyVisible = true;
	Input.m_SpectatorView = true;
	Input.m_VerificationVisible = true;
	Input.m_pVerification = &Room.Challenge(0);
	Input.m_ResourceVisible = 10;
	Input.m_ResourceSettled = 5;
	Input.m_ResourceElapsed = 42;
	Input.m_aButtons[0] = true;
	Input.m_apButtonNames[0] = "Play";
	Input.m_aButtons[1] = true;
	Input.m_apButtonNames[1] = "Pass";

	float BeforeX = 0.0f, BeforeY = 0.0f;
	ButtonPosition(Input, 1, &BeforeX, &BeforeY);
	EXPECT_FLOAT_EQ(BeforeX, CLayout::VERIFICATION_CONFIRM_X);
	EXPECT_FLOAT_EQ(BeforeY, CLayout::VERIFICATION_CONFIRM_Y);

	ResetProjectionViewFlags(Input);
	EXPECT_FALSE(Input.m_LanguageRoomVisible);
	EXPECT_FALSE(Input.m_ResourceRoomVisible);
	EXPECT_FALSE(Input.m_LobbyVisible);
	EXPECT_FALSE(Input.m_SpectatorView);
	EXPECT_FALSE(Input.m_VerificationVisible);
	EXPECT_EQ(Input.m_pVerification, nullptr);
	EXPECT_EQ(Input.m_ResourceVisible, 0);
	EXPECT_EQ(Input.m_ResourceSettled, 0);
	EXPECT_EQ(Input.m_ResourceElapsed, 0);
	EXPECT_FALSE(Input.m_ItemWheelVisible);
	EXPECT_FALSE(Input.m_ItemWheelTargetIsSpectator);
	EXPECT_EQ(Input.m_ItemWheelTargetSeat, -1);
	EXPECT_EQ(Input.m_ItemWheelTargetSpectatorSlot, -1);

	float ExpectedX = 0.0f, ExpectedY = 0.0f;
	CLayout::ButtonOffset(1, &ExpectedX, &ExpectedY);
	float AfterX = 0.0f, AfterY = 0.0f;
	ButtonPosition(Input, 1, &AfterX, &AfterY);
	EXPECT_FLOAT_EQ(AfterX, ExpectedX);
	EXPECT_FLOAT_EQ(AfterY, ExpectedY);
	EXPECT_FLOAT_EQ(AfterY, CLayout::BUTTON_Y);
	EXPECT_EQ(HitTestButton(Input, ExpectedX, ExpectedY), 1);
	EXPECT_EQ(HitTestButton(Input, CLayout::VERIFICATION_CONFIRM_X, CLayout::VERIFICATION_CONFIRM_Y), -1);

	// Defense-in-depth: even if BuildProjection is called directly with a stale
	// m_VerificationVisible flag, seated table buttons remain on CLayout::BUTTON_Y.
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	CTestInput Test;
	Test.SyncWithSession(Session);
	Test.m_Input.m_VerificationVisible = true;
	Test.m_Input.m_SpectatorView = true;
	for(int Button = 0; Button < 4; Button++)
	{
		Test.m_Input.m_aButtons[Button] = true;
		Test.m_Input.m_apButtonNames[Button] = "Play";
	}
	const CProjection Seated = BuildProjection(Session, 0, Test.m_Input);
	int ButtonCount = 0;
	for(const CVisualTee &Tee : Seated.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::BUTTON || Tee.m_Slot < CVisualId::Button(0) ||
			Tee.m_Slot >= CVisualId::Button(CVisualId::BUTTONS))
			continue;
		EXPECT_FLOAT_EQ(Tee.m_Y, CLayout::BUTTON_Y);
		ButtonCount++;
	}
	EXPECT_EQ(ButtonCount, 4);
}

TEST(DouDizhuPresentation, ItemWheelProjectionLayoutAndPrivacy)
{
	EXPECT_FALSE(RoleShowsName(EVisualRole::ITEM_OPTION));
	EXPECT_STREQ(VisualRoleName(EVisualRole::ITEM_OPTION), "item-option");
	EXPECT_EQ(CVisualId::ItemWheelOption(0), CVisualId::SeatToggle(2));
	EXPECT_EQ(CVisualId::ItemWheelOption(1), CVisualId::SeatToggle(3));
	EXPECT_NE(CVisualId::ItemWheelOption(0), CVisualId::SelfSeatLabel());
	EXPECT_NE(CVisualId::ItemWheelOption(1), CVisualId::SelfSeatLabel());

	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	CTestInput Table;
	Table.SyncWithSession(Session);
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		Table.m_Input.m_aSpectators[Index].m_ClientId = 50 + Index;
		Table.m_Input.m_aSpectators[Index].m_Identity.m_Valid = true;
		str_format(Table.m_Input.m_aSpectators[Index].m_Identity.m_aName,
			sizeof(Table.m_Input.m_aSpectators[Index].m_Identity.m_aName), "Watcher%d", Index);
	}
	Table.m_Input.m_SpectatorCount = CVisualId::SPECTATORS_SHOWN;

	// Seated viewer 0 hovering opponent seat 1 sees both options with empty names.
	Table.m_Input.m_ItemWheelVisible = true;
	Table.m_Input.m_ItemWheelTargetIsSpectator = false;
	Table.m_Input.m_ItemWheelTargetSeat = 1;
	Table.m_Input.m_ItemWheelTargetSpectatorSlot = -1;
	Table.m_Input.m_Language = ELanguage::ZH;
	const CProjection SeatedZh = BuildProjection(Session, 0, Table.m_Input);
	ASSERT_EQ(CountRole(SeatedZh, EVisualRole::ITEM_OPTION), CVisualId::ITEM_WHEEL_OPTIONS);
	const CVisualTee *pEgg = nullptr;
	const CVisualTee *pTomato = nullptr;
	for(const CVisualTee &Tee : SeatedZh.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::ITEM_OPTION)
			continue;
		EXPECT_NE(Tee.m_Id, 0);
		EXPECT_GE(Tee.m_Slot, CVisualId::ItemWheelOption(0));
		EXPECT_LE(Tee.m_Slot, CVisualId::ItemWheelOption(1));
		EXPECT_EQ(Tee.m_Seat, -1);
		EXPECT_EQ(Tee.m_Weapon, -1);
		if(Tee.m_Slot == CVisualId::ItemWheelOption(0))
		{
			EXPECT_EQ(Tee.m_CardIndex, 0);
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_item_egg");
			EXPECT_STREQ(Tee.m_aName, "");
			pEgg = &Tee;
		}
		else
		{
			EXPECT_EQ(Tee.m_CardIndex, 1);
			EXPECT_STREQ(Tee.m_aSkin, "ddz1_item_tomato");
			EXPECT_STREQ(Tee.m_aName, "");
			pTomato = &Tee;
		}
	}
	ASSERT_NE(pEgg, nullptr);
	ASSERT_NE(pTomato, nullptr);
	EXPECT_LT(pEgg->m_Y, pTomato->m_Y) << "egg must sit above tomato";

	// English labels also carry empty names.
	Table.m_Input.m_Language = ELanguage::EN;
	const CProjection SeatedEn = BuildProjection(Session, 0, Table.m_Input);
	int Options = 0;
	for(const CVisualTee &Tee : SeatedEn.m_Tees)
	{
		if(Tee.m_Role != EVisualRole::ITEM_OPTION)
			continue;
		EXPECT_STREQ(Tee.m_aName, "");
		Options++;
	}
	EXPECT_EQ(Options, CVisualId::ITEM_WHEEL_OPTIONS);
	Table.m_Input.m_Language = ELanguage::ZH;

	// Private: a seated viewer's own seat has no wheel; spectator flow is public but
	// only projects what the input asks for (and only the listed top-5 watchers).
	{
		CProjectionInput Own = Table.m_Input;
		Own.m_ItemWheelTargetSeat = 0;
		EXPECT_EQ(CountRole(BuildProjection(Session, 0, Own), EVisualRole::ITEM_OPTION), 0)
			<< "a seated viewer cannot open the wheel on their own seat";
		Own.m_ItemWheelVisible = false;
		EXPECT_EQ(CountRole(BuildProjection(Session, 0, Own), EVisualRole::ITEM_OPTION), 0);
		ResetProjectionViewFlags(Own);
		EXPECT_FALSE(Own.m_ItemWheelVisible);
		EXPECT_FALSE(Own.m_ItemWheelTargetIsSpectator);
		EXPECT_EQ(Own.m_ItemWheelTargetSeat, -1);
		EXPECT_EQ(Own.m_ItemWheelTargetSpectatorSlot, -1);
	}

	// Spectator view can open the wheel on a seat and on a real listed watcher.
	{
		CTestInput Spectator;
		Spectator.SyncWithSession(Session);
		Spectator.m_Input.m_SpectatorCount = CVisualId::SPECTATORS_SHOWN;
		for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		{
			Spectator.m_Input.m_aSpectators[Index].m_ClientId = 50 + Index;
			Spectator.m_Input.m_aSpectators[Index].m_Identity.m_Valid = true;
			str_format(Spectator.m_Input.m_aSpectators[Index].m_Identity.m_aName,
				sizeof(Spectator.m_Input.m_aSpectators[Index].m_Identity.m_aName), "Watcher%d", Index);
		}
		Spectator.m_Input.m_ItemWheelVisible = true;
		Spectator.m_Input.m_ItemWheelTargetIsSpectator = false;
		Spectator.m_Input.m_ItemWheelTargetSeat = 2;
		EXPECT_EQ(CountRole(BuildProjection(Session, -1, Spectator.m_Input), EVisualRole::ITEM_OPTION), CVisualId::ITEM_WHEEL_OPTIONS);

		Spectator.m_Input.m_ItemWheelTargetIsSpectator = true;
		Spectator.m_Input.m_ItemWheelTargetSpectatorSlot = CVisualId::SPECTATORS_SHOWN - 1;
		EXPECT_EQ(CountRole(BuildProjection(Session, -1, Spectator.m_Input), EVisualRole::ITEM_OPTION), CVisualId::ITEM_WHEEL_OPTIONS);

		// Overflow index (5) or unlisted slot is not a real target.
		Spectator.m_Input.m_ItemWheelTargetSpectatorSlot = CVisualId::SPECTATOR_OVERFLOW;
		EXPECT_EQ(CountRole(BuildProjection(Session, -1, Spectator.m_Input), EVisualRole::ITEM_OPTION), 0);
	}

	// Geometry: every seat and listed spectator target keeps its two options
	// clear of each other, the target, neighbors, Leave, Delegate, phase buttons
	// and hand cards. Right-side targets mirror left-side ones across x = 0.
	const auto CheckWheel = [](bool IsSpectator, float TargetX, float TargetY, const char *pLabel) {
		float EggX = 0.0f, EggY = 0.0f, TomatoX = 0.0f, TomatoY = 0.0f;
		CLayout::ItemWheelOptionOffset(IsSpectator, TargetX, TargetY, 0, &EggX, &EggY);
		CLayout::ItemWheelOptionOffset(IsSpectator, TargetX, TargetY, 1, &TomatoX, &TomatoY);
		EXPECT_LT(EggY, TomatoY) << pLabel;
		const float OptionGap = length(vec2(TomatoX - EggX, TomatoY - EggY));
		EXPECT_GT(OptionGap, 2.0f * CLayout::ITEM_OPTION_HIT_RADIUS) << pLabel;
		EXPECT_LT(OptionGap, 68.0f) << pLabel;
		EXPECT_GT(length(vec2(EggX - TargetX, EggY - TargetY)),
			CLayout::ITEM_TARGET_HIT_RADIUS + CLayout::ITEM_OPTION_HIT_RADIUS) << pLabel;
		EXPECT_GT(length(vec2(TomatoX - TargetX, TomatoY - TargetY)),
			CLayout::ITEM_TARGET_HIT_RADIUS + CLayout::ITEM_OPTION_HIT_RADIUS) << pLabel;
		// Hit testing resolves egg, tomato and misses the target centre.
		EXPECT_EQ(HitTestItemWheelOption(IsSpectator, TargetX, TargetY, EggX, EggY), 0) << pLabel;
		EXPECT_EQ(HitTestItemWheelOption(IsSpectator, TargetX, TargetY, TomatoX, TomatoY), 1) << pLabel;
		EXPECT_EQ(HitTestItemWheelOption(IsSpectator, TargetX, TargetY, TargetX, TargetY), -1) << pLabel;
	};

	for(int Relative = 1; Relative < TABLE_SEATS; Relative++)
	{
		float SeatX = 0.0f, SeatY = 0.0f;
		CLayout::SeatOffset(Relative, &SeatX, &SeatY);
		CheckWheel(false, SeatX, SeatY, "seat");
	}
	for(int Slot = 0; Slot < CVisualId::SPECTATORS_SHOWN; Slot++)
	{
		float SpecX = 0.0f, SpecY = 0.0f;
		CLayout::SpectatorOffset(Slot, &SpecX, &SpecY);
		CheckWheel(true, SpecX, SpecY, "spectator");
	}

	// Mirror symmetry across x = 0.
	{
		float LeftX = 0.0f, LeftY = 0.0f, RightX = 0.0f, RightY = 0.0f;
		CLayout::ItemWheelOptionOffset(false, -180.0f, -260.0f, 0, &LeftX, &LeftY);
		CLayout::ItemWheelOptionOffset(false, 180.0f, -260.0f, 0, &RightX, &RightY);
		EXPECT_FLOAT_EQ(LeftX, -RightX);
		EXPECT_FLOAT_EQ(LeftY, RightY);
	}

	// No option overlaps any fixed UI control that could receive a click.
	{
		float aTargets[][2] = {
			{CLayout::OTHER_RIGHT_X, CLayout::OTHER_Y},
			{CLayout::OTHER_LEFT_X, CLayout::OTHER_Y},
		};
		for(int Target = 0; Target < 2; Target++)
		{
			for(int Option = 0; Option < CVisualId::ITEM_WHEEL_OPTIONS; Option++)
			{
				float OX = 0.0f, OY = 0.0f;
				CLayout::ItemWheelOptionOffset(false, aTargets[Target][0], aTargets[Target][1], Option, &OX, &OY);
				EXPECT_GT(length(vec2(OX - CLayout::TABLE_LEAVE_X, OY - CLayout::TABLE_LEAVE_Y)),
					CLayout::ITEM_OPTION_HIT_RADIUS + CLayout::BUTTON_HIT_RADIUS);
				EXPECT_GT(length(vec2(OX - CLayout::DELEGATE_BUTTON_X, OY - CLayout::DELEGATE_BUTTON_Y)),
					CLayout::ITEM_OPTION_HIT_RADIUS + CLayout::BUTTON_HIT_RADIUS);
				for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
				{
					float BX = 0.0f, BY = 0.0f;
					CLayout::ButtonOffset(Button, &BX, &BY);
					EXPECT_GT(length(vec2(OX - BX, OY - BY)), CLayout::ITEM_OPTION_HIT_RADIUS + CLayout::BUTTON_HIT_RADIUS);
				}
				for(int Card = 0; Card < MAX_HAND_CARDS; Card++)
				{
					float CX = 0.0f, CY = 0.0f;
					CLayout::HandCardOffset(Card, false, &CX, &CY);
					const float DX = std::max(std::fabs(OX - CX) - CLayout::HAND_HIT_HALF_WIDTH, 0.0f);
					const float DY = std::max(std::fabs(OY - CY) - CLayout::HAND_HIT_HALF_HEIGHT, 0.0f);
					EXPECT_GT(std::hypot(DX, DY), CLayout::ITEM_OPTION_HIT_RADIUS) << "card " << Card;
				}
			}
		}
	}

	// No option overlaps any other listed target avatar.
	for(int Slot = 0; Slot < CVisualId::SPECTATORS_SHOWN; Slot++)
	{
		float SpecX = 0.0f, SpecY = 0.0f;
		CLayout::SpectatorOffset(Slot, &SpecX, &SpecY);
		for(int Option = 0; Option < CVisualId::ITEM_WHEEL_OPTIONS; Option++)
		{
			float OX = 0.0f, OY = 0.0f;
			CLayout::ItemWheelOptionOffset(true, SpecX, SpecY, Option, &OX, &OY);
			for(int Other = 0; Other < CVisualId::SPECTATORS_SHOWN; Other++)
			{
				if(Other == Slot)
					continue;
				float OtherX = 0.0f, OtherY = 0.0f;
				CLayout::SpectatorOffset(Other, &OtherX, &OtherY);
				EXPECT_GT(length(vec2(OX - OtherX, OY - OtherY)),
					CLayout::ITEM_TARGET_HIT_RADIUS + CLayout::ITEM_OPTION_HIT_RADIUS)
					<< "slot " << Slot << " option " << Option << " overlaps watcher " << Other;
			}
		}
	}
}
