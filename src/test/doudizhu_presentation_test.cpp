#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/cards.h>
#include <game/server/doudizhu/presentation.h>
#include <game/server/doudizhu/resources.h>
#include <game/server/doudizhu/rules.h>
#include <game/server/doudizhu/session.h>

#include <base/str.h>
#include <base/vmath.h>

#include <engine/shared/protocol.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace doudizhu;

namespace
{
const uint64_t s_aSeed[2] = {0x0F1E2D3C4B5A6978ULL, 0x8877665544332211ULL};

CConfig FastConfig()
{
	CConfig Config;
	Config.m_DealTicks = 2;
	Config.m_BidTicks = 4;
	Config.m_RobTicks = 4;
	Config.m_RevealTicks = 4;
	Config.m_PlayTicks = 4;
	Config.m_SettleTicks = 2;
	return Config;
}

// Drives a deterministic session to the playing phase so the projection has
// real hands, a landlord, a bottom card set and a last play slot.
void StartPlaying(CTableSession &Session)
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
	if(Session.State() == ESessionState::REVEAL)
	{
		ASSERT_TRUE(Session.DeclineReveal(aError, sizeof(aError))) << aError;
	}

	ASSERT_EQ(Session.State(), ESessionState::PLAYING);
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

	// Mirrors what the controller does each snapshot: the public last play is
	// wired in from the session, because the projection never reads it itself.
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

// Only the viewer ever sees card faces. Every other seat is reduced to backs,
// and a public only projection has no faces at all.
TEST(DouDizhuPresentation, CardFacesArePrivateToTheViewer)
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
// a selected card.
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
		// Just outside the hit radius there is no hit for that card.
		EXPECT_NE(HitTestHandCard(Test.m_Input, HandSize, X, Y + CLayout::HAND_HIT_RADIUS + 12.0f), Index);
	}

	// A selected card is drawn higher; the hit area moves with it.
	Test.m_aSelected[2] = true;
	float X = 0.0f, Y = 0.0f;
	CLayout::HandCardOffset(2, true, &X, &Y);
	EXPECT_LT(Y, CLayout::HAND_Y);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, X, Y), 2);

	// Buttons: only enabled slots are hittable.
	for(int Button = 0; Button < 4; Button++)
		Test.m_Input.m_aButtons[Button] = false;
	Test.m_Input.m_aButtons[1] = true;

	float ButtonX = 0.0f, ButtonY = 0.0f;
	CLayout::ButtonOffset(1, &ButtonX, &ButtonY);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY), 1);
	EXPECT_EQ(HitTestButton(Test.m_Input, ButtonX, ButtonY + CLayout::BUTTON_HIT_RADIUS + 20.0f), -1);

	float DisabledX = 0.0f, DisabledY = 0.0f;
	CLayout::ButtonOffset(0, &DisabledX, &DisabledY);
	EXPECT_EQ(HitTestButton(Test.m_Input, DisabledX, DisabledY), -1);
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
// layout uses two rows of ten. The geometry has to stay unambiguous: two cards may
// never share a point, and the row step has to be at least the hit diameter so the
// rows cannot be confused either.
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

	// The two rows must not share a hit region.
	EXPECT_GT(CLayout::HAND_ROW_STEP_Y, 2.0f * CLayout::HAND_HIT_RADIUS);
	// Neighbouring columns do overlap, which is why the hit test has to pick the
	// nearest card instead of the first one.
	EXPECT_LT(CLayout::HAND_STEP_X, 2.0f * CLayout::HAND_HIT_RADIUS);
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

	// Just outside the hit radius of the last card there is no hit at all, which
	// also proves the test is not merely returning some index.
	float LastX = 0.0f, LastY = 0.0f;
	CLayout::HandCardOffset(HandSize - 1, false, &LastX, &LastY);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LastX, LastY + CLayout::HAND_HIT_RADIUS + 30.0f), -1);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, 0.0f, 0.0f), -1);

	// A selected last card moves with its lift.
	Test.m_aSelected[HandSize - 1] = true;
	float LiftedX = 0.0f, LiftedY = 0.0f;
	CLayout::HandCardOffset(HandSize - 1, true, &LiftedX, &LiftedY);
	EXPECT_FLOAT_EQ(LiftedY, LastY - CLayout::HAND_SELECTED_LIFT);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LiftedX, LiftedY), HandSize - 1);
}

// The hit circles of neighbouring cards overlap after the column step shrank, so
// the hit test has to choose the nearest card. Choosing the first card inside the
// radius would make the right half of every card unselectable.
TEST(DouDizhuPresentation, HitTestPicksNearest)
{
	CTableSession Session;
	ASSERT_NO_FATAL_FAILURE(StartPlaying(Session));
	const int Landlord = Session.LandlordSeat();
	ASSERT_GE(Landlord, 0);
	const int HandSize = static_cast<int>(Session.Seat(Landlord).m_Hand.size());
	ASSERT_GE(HandSize, 4);

	CTestInput Test;
	Test.m_Input.m_VisibleHandCards = MAX_HAND_CARDS;

	// A point between card 2 and card 3 that lies inside both hit circles has to
	// resolve to the nearer card, not to the lower index.
	float LeftX = 0.0f, LeftY = 0.0f, RightX = 0.0f, RightY = 0.0f;
	CLayout::HandCardOffset(2, false, &LeftX, &LeftY);
	CLayout::HandCardOffset(3, false, &RightX, &RightY);
	ASSERT_FLOAT_EQ(LeftY, RightY);

	const float Overlap = RightX - LeftX;
	ASSERT_LT(Overlap, 2.0f * CLayout::HAND_HIT_RADIUS) << "the test needs overlapping circles";

	// The points have to sit inside both circles, which is the band
	// [Overlap - radius, radius] measured from the left centre. 40% and 60% of
	// the step land inside that band for any step above radius and below twice
	// the radius, and they are clearly nearer to one card each.
	const float NearRight = LeftX + Overlap * 0.6f;
	const float NearLeft = LeftX + Overlap * 0.4f;
	ASSERT_LT(std::fabs(NearRight - RightX), CLayout::HAND_HIT_RADIUS);
	ASSERT_LT(std::fabs(NearRight - LeftX), CLayout::HAND_HIT_RADIUS);
	ASSERT_LT(std::fabs(NearLeft - RightX), CLayout::HAND_HIT_RADIUS);
	ASSERT_LT(std::fabs(NearLeft - LeftX), CLayout::HAND_HIT_RADIUS);
	ASSERT_LT(std::fabs(NearRight - RightX), std::fabs(NearRight - LeftX)) << "probe is not nearer card 3";
	ASSERT_LT(std::fabs(NearLeft - LeftX), std::fabs(NearLeft - RightX)) << "probe is not nearer card 2";

	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, NearRight, LeftY), 3);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, NearLeft, LeftY), 2);

	// The same holds vertically between the two rows.
	float UpperX = 0.0f, UpperY = 0.0f, LowerX = 0.0f, LowerY = 0.0f;
	CLayout::HandCardOffset(0, false, &UpperX, &UpperY);
	CLayout::HandCardOffset(CLayout::HAND_CARDS_PER_ROW, false, &LowerX, &LowerY);
	EXPECT_FLOAT_EQ(UpperX, LowerX);
	const float RowStep = LowerY - UpperY;
	EXPECT_GT(RowStep, 2.0f * CLayout::HAND_HIT_RADIUS) << "rows must not overlap";
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, UpperX, UpperY), 0);
	EXPECT_EQ(HitTestHandCard(Test.m_Input, HandSize, LowerX, LowerY), CLayout::HAND_CARDS_PER_ROW);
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
				const float Distance = std::sqrt(
					(ButtonX - CardX) * (ButtonX - CardX) + (ButtonY - CardY) * (ButtonY - CardY));
				EXPECT_GT(Distance, CLayout::HAND_HIT_RADIUS + CLayout::BUTTON_HIT_RADIUS)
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
// actually in the game, and never the id of the viewer itself. A collision would
// replace a real tee with a card on the viewing client.
TEST(DouDizhuPresentation, VisualIdMapSkipsOccupiedAndViewer)
{
	bool aOccupied[MAX_CLIENTS] = {};
	aOccupied[0] = true;
	aOccupied[5] = true;
	aOccupied[127] = true;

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
	// so the existing press order cannot be ambiguous.
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		float CardX = 0.0f, CardY = 0.0f;
		CLayout::HandCardOffset(Index, false, &CardX, &CardY);
		const float Distance = std::sqrt((ToggleX - CardX) * (ToggleX - CardX) + (ToggleY - CardY) * (ToggleY - CardY));
		EXPECT_GT(Distance, CLayout::HAND_HIT_RADIUS + CLayout::BUTTON_HIT_RADIUS) << "card " << Index;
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
	for(int Button = 0; Button < CVisualId::BUTTONS; Button++)
		Slots.insert(CVisualId::Button(Button));
	for(int Index = 0; Index < MAX_HAND_CARDS; Index++)
	{
		Slots.insert(CVisualId::OwnCard(Index));
		Slots.insert(CVisualId::PlayedCard(Index));
	}
	EXPECT_EQ(Slots.size(), 2u + 1u + 1u + 1u + static_cast<size_t>(CVisualId::BUTTONS) +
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
	constexpr float BACK_ROW_STEP_Y = 34.0f;
	constexpr float BACK_OFFSET_Y = 40.0f;

	// Lowest drawn edge of the opponent back block: second row centre plus half a
	// card.
	const float BackBottom = CLayout::OTHER_Y + BACK_OFFSET_Y + BACK_ROW_STEP_Y + HALF_TEE;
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


// The resource manifest is the contract between the asset generator and the
// resource room: every name in it has to exist as a skin, and every card face
// has to be spelled the way FormatSkinName spells it. Comparing against
// FormatSkinName instead of re-listing the 52 names keeps the two in step.
TEST(DouDizhuPresentation, ResourceManifestCoversEveryTableSkin)
{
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
	EXPECT_EQ(Seen.count("ddz1_button"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_load"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_join"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_spectate"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_leave"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_ai"), 1u);
	EXPECT_EQ(Seen.count("ddz1_button_human"), 1u);

	// Out of range indices are rejected instead of reading past the table.
	EXPECT_STREQ(ResourceSkinName(-1), "");
	EXPECT_STREQ(ResourceSkinName(RESOURCE_SKIN_COUNT), "");
	EXPECT_EQ(ResourceSkinIndex(""), -1);
	EXPECT_EQ(ResourceSkinIndex(nullptr), -1);
	EXPECT_EQ(ResourceSkinIndex("ddz1_not_a_skin"), -1);
}

// The labelled buttons sit in one block at the tail of the manifest, and the
// label of an entry is readable through the same index the grid uses.
TEST(DouDizhuPresentation, ResourceButtonsCarryTheirLabels)
{
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON), "ready");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON + RESOURCE_LABELLED_BUTTONS - 1), "leave");
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_load"), RESOURCE_SKIN_COUNT - 3);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_spectate"), RESOURCE_SKIN_COUNT - 2);
	EXPECT_EQ(ResourceSkinIndex("ddz1_button_leave"), RESOURCE_SKIN_COUNT - 1);
	// Card faces, the back and the empty frame carry no label.
	EXPECT_STREQ(ResourceButtonLabel(0), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_BACK_INDEX), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_EMPTY_BUTTON_INDEX), "");
	EXPECT_STREQ(ResourceButtonLabel(RESOURCE_FIRST_LABELLED_BUTTON - 1), "");
}

// The resource room borrows table slots because a dedicated segment would push
// COUNT past MAX_CLIENTS. Its single button is snapped in the same frame as the
// entries, so it must not be borrowed by any entry.
TEST(DouDizhuPresentation, ResourceSlotsAreUniqueAndLeaveTheRoomButtonFree)
{
	std::set<int> Slots;
	for(int Index = 0; Index < RESOURCE_SKIN_COUNT; Index++)
	{
		const int Slot = CVisualId::ResourceSlot(Index);
		ASSERT_GE(Slot, 0) << Index;
		ASSERT_LT(Slot, CVisualId::COUNT) << Index;
		EXPECT_TRUE(Slots.insert(Slot).second) << "slot " << Slot << " used twice";
		EXPECT_NE(Slot, CVisualId::Button(1)) << Index;
	}
	EXPECT_EQ(static_cast<int>(Slots.size()), RESOURCE_SKIN_COUNT);
	EXPECT_EQ(CVisualId::ResourceSlot(-1), -1);
	EXPECT_EQ(CVisualId::ResourceSlot(RESOURCE_SKIN_COUNT), -1);

	// The button the room needs is exactly the slot nobody borrowed.
	EXPECT_EQ(CVisualId::ResourceLoadButton(), CVisualId::Button(1));
	EXPECT_EQ(Slots.count(CVisualId::ResourceLoadButton()), 0u);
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
	// The settled room shows the whole manifest. The reveal itself is timed by
	// CResourceRoom; the projection only draws what that state reports.
	Input.m_ResourceVisible = RESOURCE_SKIN_COUNT;
	Input.m_ResourceSettled = RESOURCE_SKIN_COUNT;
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
	CProjectionInput Input = ResourceInput(5);
	const CProjection Projection = BuildResourceProjection(Input);

	ASSERT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_SKIN_COUNT);
	ASSERT_EQ(CountRole(Projection, EVisualRole::BUTTON), 1);
	ASSERT_EQ(static_cast<int>(Projection.m_Tees.size()), RESOURCE_SKIN_COUNT + 1);

	std::set<int> Ids;
	int ResourceIndex = 0;
	for(const CVisualTee &Tee : Projection.m_Tees)
	{
		// Every object of one snapshot has its own id, the buttons included.
		EXPECT_TRUE(Ids.insert(Tee.m_Id).second) << "duplicate id " << Tee.m_Id;
		EXPECT_GE(Tee.m_Id, 0);
		EXPECT_LT(Tee.m_Id, MAX_CLIENTS);
		if(Tee.m_Role != EVisualRole::RESOURCE_SKIN)
			continue;
		ASSERT_EQ(Tee.m_CardIndex, ResourceIndex);
		EXPECT_EQ(Tee.m_Slot, CVisualId::ResourceSlot(ResourceIndex));
		EXPECT_STREQ(Tee.m_aSkin, ResourceSkinName(ResourceIndex));
		EXPECT_STREQ(Tee.m_aName, "");
		EXPECT_EQ(Tee.m_Seat, -1);
		EXPECT_EQ(Tee.m_Score, ResourceIndex + 1);
		ResourceIndex++;
	}
	EXPECT_EQ(ResourceIndex, RESOURCE_SKIN_COUNT);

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
	int MinRow = RESOURCE_SKIN_COUNT, MaxRow = 0;
	float LowestY = -100000.0f;
	for(int Index = 0; Index < RESOURCE_SKIN_COUNT; Index++)
	{
		float X = 0.0f, Y = 0.0f;
		CLayout::ResourceSkinOffset(Index, RESOURCE_SKIN_COUNT, &X, &Y);
		EXPECT_TRUE(Cells.insert(std::make_pair(static_cast<int>(X), static_cast<int>(Y))).second) << Index;

		const int Row = Index / CLayout::RESOURCE_COLUMNS;
		const int Col = Index % CLayout::RESOURCE_COLUMNS;
		EXPECT_FLOAT_EQ(X, CLayout::RESOURCE_FIRST_X + CLayout::RESOURCE_STEP_X * Col);
		EXPECT_FLOAT_EQ(Y, CLayout::RESOURCE_FIRST_Y + CLayout::RESOURCE_STEP_Y * Row);
		MinRow = std::min(MinRow, Row);
		MaxRow = std::max(MaxRow, Row);
		LowestY = std::max(LowestY, Y);
	}
	ASSERT_EQ(static_cast<int>(Cells.size()), RESOURCE_SKIN_COUNT);
	EXPECT_EQ(MinRow, 0);
	EXPECT_LT(MaxRow * CLayout::RESOURCE_COLUMNS, RESOURCE_SKIN_COUNT);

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
		EXPECT_LT(length(vec2(X, Y)), 360.0f);
		EXPECT_LT(Y - HALF_TEE, GridBottom + 1000.0f);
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
		Input.m_ResourceVisible = RESOURCE_SKIN_COUNT;
		Input.m_ResourceSettled = RESOURCE_SKIN_COUNT;
		Input.m_aButtons[1] = true;
		Input.m_apButtonNames[1] = "Load";
		const CProjection Projection = BuildResourceProjection(Input);
		ASSERT_EQ(CountRole(Projection, EVisualRole::RESOURCE_SKIN), RESOURCE_SKIN_COUNT);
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
	EXPECT_EQ(Room.VisibleCount(3, 100), 1);
	EXPECT_EQ(Room.VisibleCount(3, 101), 1);
	EXPECT_EQ(Room.VisibleCount(3, 102), 2);
	EXPECT_EQ(Room.SettledCount(3, 100), 0);

	const int LastVisible = 100 + (RESOURCE_SKIN_COUNT - 1) * RESOURCE_REVEAL_STEP_TICKS;
	EXPECT_EQ(Room.VisibleCount(3, LastVisible), RESOURCE_SKIN_COUNT);
	EXPECT_FALSE(Room.Tick(3, LastVisible)) << "the last entry is still flying";
	EXPECT_FALSE(Room.IsReady(3));
	const int LastSettled = LastVisible + RESOURCE_ENTRY_FLIGHT_TICKS;
	EXPECT_EQ(Room.SettledCount(3, LastSettled), RESOURCE_SKIN_COUNT);
	EXPECT_TRUE(Room.Tick(3, LastSettled));
	EXPECT_TRUE(Room.IsReady(3));
	EXPECT_FALSE(Room.InRoom(3));

	// A ready client cannot start the reveal again, and clearing one client has
	// no effect on another.
	EXPECT_FALSE(Room.StartLoading(3, LastSettled + 100));
	EXPECT_TRUE(Room.StartLoading(5, 500));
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
