#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/presentation.h>

#include <base/str.h>

#include <generated/protocol.h>

#include <gtest/gtest.h>

#include <cstring>

using namespace doudizhu;

TEST(DouDizhuInteraction, BotLevelsAndDynamicIdentity)
{
	EXPECT_STREQ(BotIdentityName(EBotLevel::BASIC), "AI 新手");
	EXPECT_STREQ(BotIdentityName(EBotLevel::ADVANCED), "AI 高手");
	EXPECT_STREQ(BotIdentityName(EBotLevel::EXPERT), "AI 老千");
	EXPECT_STREQ(BotLevelName(EBotLevel::EXPERT), "expert");
	EXPECT_EQ(BotLevelFromInt(2, EBotLevel::BASIC), EBotLevel::EXPERT);
	EXPECT_EQ(BotLevelFromInt(9, EBotLevel::ADVANCED), EBotLevel::ADVANCED);

	EXPECT_EQ(ResolveBotLevel(0, 0), EBotLevel::BASIC);
	EXPECT_EQ(ResolveBotLevel(1, 99), EBotLevel::ADVANCED);
	EXPECT_EQ(ResolveBotLevel(2, 101), EBotLevel::EXPERT);
	EXPECT_EQ(ResolveBotLevel(-1, 0), EBotLevel::BASIC);
	EXPECT_EQ(ResolveBotLevel(-1, 1), EBotLevel::ADVANCED);
	EXPECT_EQ(ResolveBotLevel(-1, 2), EBotLevel::EXPERT);

	for(int Level = 0; Level < 3; Level++)
	{
		const CVisualIdentity Identity = ServerDrivenIdentity(0, static_cast<EBotLevel>(Level));
		EXPECT_TRUE(Identity.m_Valid);
		EXPECT_STREQ(Identity.m_aName, BotIdentityName(static_cast<EBotLevel>(Level)));
		EXPECT_STREQ(Identity.m_aSkin, "default");
		EXPECT_EQ(Identity.m_Country, -1);
	}
	EXPECT_FALSE(ServerDrivenIdentity(-1, EBotLevel::BASIC).m_Valid);
	EXPECT_FALSE(ServerDrivenIdentity(3, EBotLevel::BASIC).m_Valid);
}

TEST(DouDizhuInteraction, SeatDrivenPredicateAndPrices)
{
	EXPECT_TRUE(IsSeatDriven(true, false, false));
	EXPECT_TRUE(IsSeatDriven(false, true, false));
	EXPECT_TRUE(IsSeatDriven(false, false, true));
	EXPECT_FALSE(IsSeatDriven(false, false, false));

	EXPECT_EQ(ItemPrice(EItemKind::EGG), EGG_PRICE);
	EXPECT_EQ(ItemPrice(EItemKind::TOMATO), TOMATO_PRICE);
	EXPECT_EQ(EGG_PRICE, 10);
	EXPECT_EQ(TOMATO_PRICE, 25);
	EXPECT_STREQ(ItemToken(EItemKind::EGG), "egg");
	EXPECT_STREQ(ItemToken(EItemKind::TOMATO), "tomato");
	EXPECT_STREQ(ItemEnglishName(EItemKind::EGG), "egg");
	EXPECT_STREQ(ItemChineseName(EItemKind::TOMATO), "西红柿");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::EGG, ELanguage::EN), "10");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::EGG, ELanguage::ZH), "10豆");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::TOMATO, ELanguage::EN), "25");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::TOMATO, ELanguage::ZH), "25豆");
}

TEST(DouDizhuInteraction, ItemTargetsRespectViewerRotationAndOverflow)
{
	CSpectatorVisual aSpectators[CVisualId::SPECTATORS_SHOWN];
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		aSpectators[Index].m_ClientId = 10 + Index;
		str_format(aSpectators[Index].m_Identity.m_aName, sizeof(aSpectators[Index].m_Identity.m_aName), "W%d", Index);
	}
	bool aOccupied[TABLE_SEATS] = {true, true, true};

	float RightX = 0.0f, RightY = 0.0f;
	CLayout::SeatOffset(1, &RightX, &RightY);
	// Seated viewer 0 sees relative seat 1 as authoritative seat 1.
	CItemTarget Target = ResolveItemTarget(0, 3, 100, RightX, RightY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(Target.m_Seat, 1);
	EXPECT_EQ(Target.m_ClientId, -1);

	// Seated viewer 2 sees relative seat 1 as authoritative seat 0 (wrap).
	Target = ResolveItemTarget(2, 3, 102, RightX, RightY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(Target.m_Seat, 0);

	// Own seat relative 0 is never an item target from a seated view.
	Target = ResolveItemTarget(0, 3, 100, CLayout::OWN_X, CLayout::OWN_Y, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::NONE);

	// An empty seat is skipped.
	bool aEmpty[TABLE_SEATS] = {true, false, true};
	Target = ResolveItemTarget(0, 3, 100, RightX, RightY, aEmpty, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::NONE);

	// Spectator viewer can target all three occupied seats.
	float MiddleX = 0.0f, MiddleY = 0.0f;
	CLayout::SeatOffset(0, &MiddleX, &MiddleY);
	Target = ResolveItemTarget(-1, 3, 200, RightX, RightY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(Target.m_Seat, 1);
	Target = ResolveItemTarget(-1, 3, 200, MiddleX, MiddleY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(Target.m_Seat, 0);

	// Top-5 watcher avatar works for both seated and spectator viewers.
	float WatcherX = 0.0f, WatcherY = 0.0f;
	CLayout::SpectatorOffset(2, &WatcherX, &WatcherY);
	Target = ResolveItemTarget(-1, 3, 200, WatcherX, WatcherY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(Target.m_ClientId, 12);
	Target = ResolveItemTarget(0, 3, 100, WatcherX, WatcherY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(Target.m_ClientId, 12);

	// The viewer's own watcher slot is not a target.
	Target = ResolveItemTarget(-1, 3, 12, WatcherX, WatcherY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::NONE);

	// The overflow position is geometry only and must not resolve to a real watcher.
	float OverflowX = 0.0f, OverflowY = 0.0f;
	CLayout::SpectatorOffset(CVisualId::SPECTATOR_OVERFLOW, &OverflowX, &OverflowY);
	Target = ResolveItemTarget(-1, 3, 200, OverflowX, OverflowY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::NONE);
}

TEST(DouDizhuInteraction, EffectsAndSearchSchedule)
{
	const vec2 Own = SeatEffectPosition(0, 0, 3);
	const vec2 Opp = SeatEffectPosition(0, 1, 3);
	EXPECT_FLOAT_EQ(Own.x, 0.0f);
	EXPECT_FLOAT_EQ(Own.y, -38.0f);
	EXPECT_NEAR(Opp.x, 180.0f, 0.01f);
	EXPECT_NEAR(Opp.y, -260.0f - 38.0f, 0.01f);

	const int Worlds = 2, Candidates = 4, Playouts = 2;
	const int Total = SearchTotalUnits(Worlds, Candidates, Playouts);
	ASSERT_EQ(Total, 16);
	const int Deals = 2;
	int aWorldCount[MAX_SEATS] = {};
	for(int Index = 0; Index < Deals; Index++)
	{
		CSearchSchedule Schedule;
		for(int Unit = 0; Unit < Total; Unit++)
		{
			ASSERT_TRUE(NextSearchUnit(Schedule, Worlds, Candidates, Playouts));
			EXPECT_GE(Schedule.m_Candidate, 0);
			EXPECT_LT(Schedule.m_Candidate, Candidates);
			aWorldCount[Schedule.m_World]++;
		}
	}
	EXPECT_EQ(aWorldCount[0], Deals * Candidates * Playouts);
	EXPECT_EQ(aWorldCount[1], Deals * Candidates * Playouts);
	// Every candidate must be visited once per world/playout stream.
	CSearchSchedule Check;
	int aPerCandidate[MAX_SEATS] = {};
	for(int Unit = 0; Unit < Total; Unit++)
	{
		ASSERT_TRUE(NextSearchUnit(Check, Worlds, Candidates, Playouts));
		aPerCandidate[Check.m_Candidate]++;
	}
	for(int Candidate = 0; Candidate < Candidates; Candidate++)
		EXPECT_EQ(aPerCandidate[Candidate], Worlds * Playouts);
	EXPECT_FALSE(NextSearchUnit(Check, Worlds, Candidates, Playouts));
}

TEST(DouDizhuInteraction, ItemModesAndTrajectory)
{
	EXPECT_STREQ(ItemSkinName(EItemKind::EGG), "ddz1_item_egg");
	EXPECT_STREQ(ItemSkinName(EItemKind::TOMATO), "ddz1_item_tomato");

	CSpectatorVisual aSpectators[CVisualId::SPECTATORS_SHOWN];
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		aSpectators[Index].m_ClientId = 20 + Index;
		str_format(aSpectators[Index].m_Identity.m_aName, sizeof(aSpectators[Index].m_Identity.m_aName), "W%d", Index);
	}
	bool aOccupied[TABLE_SEATS] = {true, true, true};
	float WatcherX = 0.0f, WatcherY = 0.0f;
	CLayout::SpectatorOffset(1, &WatcherX, &WatcherY);
	const CItemTarget SeatedWatcher = ResolveItemTarget(0, 3, 100, WatcherX, WatcherY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(SeatedWatcher.m_Kind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(SeatedWatcher.m_ClientId, 21);
	float RightX = 0.0f, RightY = 0.0f;
	CLayout::SeatOffset(1, &RightX, &RightY);
	const CItemTarget SeatedOpponent = ResolveItemTarget(0, 3, 100, RightX, RightY, aOccupied, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(SeatedOpponent.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(SeatedOpponent.m_Seat, 1);

	vec2 Start(0.0f, 0.0f), End(0.0f, 0.0f);
	ASSERT_TRUE(ResolveItemTrajectory(0, 3, 0, -1, 1, -1, 0.0f, 16.0f, &Start));
	ASSERT_TRUE(ResolveItemTrajectory(0, 3, 0, -1, 1, -1, 16.0f, 16.0f, &End));
	EXPECT_FLOAT_EQ(Start.x, 0.0f);
	EXPECT_NEAR(Start.y, -38.0f, 0.01f);
	EXPECT_NEAR(End.x, 180.0f, 0.01f);
	EXPECT_NEAR(End.y, -260.0f - 38.0f, 0.01f);
	vec2 Mid;
	ASSERT_TRUE(ResolveItemTrajectory(0, 3, 0, -1, 1, -1, 8.0f, 16.0f, &Mid));
	EXPECT_NEAR(Mid.x, 90.0f, 0.01f);
	EXPECT_NEAR(Mid.y, -38.0f + (-298.0f + 38.0f) * 0.5f - 64.0f, 0.01f);
	EXPECT_TRUE(ResolveItemTrajectory(0, 3, -1, 0, 1, -1, 8.0f, 16.0f, &Mid));
	EXPECT_FALSE(ResolveItemTrajectory(0, 3, 0, -1, -1, -1, 0.0f, 16.0f, &Mid));
	EXPECT_FALSE(ResolveItemTrajectory(0, 3, 0, -1, 1, -1, 0.0f, 0.0f, &Mid));
	EXPECT_FALSE(ResolveItemTrajectory(0, 3, 0, -1, 3, -1, 0.0f, 16.0f, &Mid));
}

TEST(DouDizhuInteraction, SettlementWinnerMatchesWinningSide)
{
	CSettleResult Invalid;
	for(int Seat = -1; Seat <= TABLE_SEATS; Seat++)
		EXPECT_FALSE(SeatWonSettlement(Invalid, Seat)) << "seat " << Seat;

	CSettleResult LandlordWon;
	LandlordWon.m_Valid = true;
	LandlordWon.m_LandlordWon = true;
	LandlordWon.m_LandlordSeat = 1;
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
		EXPECT_EQ(SeatWonSettlement(LandlordWon, Seat), Seat == 1) << "landlord win, seat " << Seat;
	EXPECT_FALSE(SeatWonSettlement(LandlordWon, -1));
	EXPECT_FALSE(SeatWonSettlement(LandlordWon, TABLE_SEATS));

	CSettleResult FarmersWon;
	FarmersWon.m_Valid = true;
	FarmersWon.m_LandlordWon = false;
	FarmersWon.m_LandlordSeat = 2;
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
		EXPECT_EQ(SeatWonSettlement(FarmersWon, Seat), Seat != 2) << "farmer win, seat " << Seat;

	// A malformed result without a seated landlord cannot make every seat win.
	CSettleResult NoLandlord;
	NoLandlord.m_Valid = true;
	NoLandlord.m_LandlordWon = false;
	NoLandlord.m_LandlordSeat = -1;
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
		EXPECT_FALSE(SeatWonSettlement(NoLandlord, Seat)) << "no landlord, seat " << Seat;
}

TEST(DouDizhuInteraction, VictoryTrailEligibilityOnlyKeepsLastConnectedWinners)
{
	bool aEligible[MAX_CLIENTS] = {};
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, -1));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, MAX_CLIENTS));
	ClearVictoryTrailEligibility(aEligible, MAX_CLIENTS, -1);
	ClearVictoryTrailEligibility(aEligible, MAX_CLIENTS, MAX_CLIENTS);

	CSettleResult LandlordWon;
	LandlordWon.m_Valid = true;
	LandlordWon.m_LandlordWon = true;
	LandlordWon.m_LandlordSeat = 1;
	int aSeatClients[TABLE_SEATS] = {10, 11, 12};
	bool aSeatBots[TABLE_SEATS] = {false, false, false};
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, LandlordWon, TABLE_SEATS, aSeatClients, aSeatBots);
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 10));
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 11));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 12));

	// The next hand starts: the older winner's eligibility is cleared before
	// any new result exists.
	ResetVictoryTrailEligibility(aEligible, MAX_CLIENTS);
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 11));

	// A farmer win belongs to both farmers.
	CSettleResult FarmersWon;
	FarmersWon.m_Valid = true;
	FarmersWon.m_LandlordWon = false;
	FarmersWon.m_LandlordSeat = 2;
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, FarmersWon, TABLE_SEATS, aSeatClients, aSeatBots);
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 10));
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 11));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 12));

	// A winner leaving the server loses the trail immediately; repeated clearing
	// or a new occupant of the same client id cannot restore it without a win.
	ClearVictoryTrailEligibility(aEligible, MAX_CLIENTS, 10);
	ClearVictoryTrailEligibility(aEligible, MAX_CLIENTS, 10);
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 10));

	// A newer settlement replaces the whole set rather than accumulating.
	int aNewClients[TABLE_SEATS] = {12, 13, 14};
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, LandlordWon, TABLE_SEATS, aNewClients, aSeatBots);
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 10));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 11));
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 13));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 12));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 14));

	// A seat whose hand was handed to the server cannot award its old client id.
	bool aBots[TABLE_SEATS] = {false, true, false};
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, FarmersWon, TABLE_SEATS, aNewClients, aBots);
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 12));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 13));
	EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 14));

	// Out-of-range client ids in a seat table are ignored; an invalid result
	// clears everything.
	int aInvalidClients[TABLE_SEATS] = {MAX_CLIENTS, 14, -1};
	bool aNoBots[TABLE_SEATS] = {false, false, false};
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, FarmersWon, TABLE_SEATS, aInvalidClients, aNoBots);
	EXPECT_TRUE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, 14));
	CSettleResult Invalid;
	ReplaceVictoryTrailEligibility(aEligible, MAX_CLIENTS, Invalid, TABLE_SEATS, aNewClients, aNoBots);
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		EXPECT_FALSE(IsVictoryTrailEligible(aEligible, MAX_CLIENTS, Client)) << "client " << Client;
}

TEST(DouDizhuInteraction, FixedViewWeaponSnapshotClearsActiveAndInventoryFlags)
{
	const int Hidden = FixedViewHiddenWeaponFlags();
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_HAMMER) != 0);
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_GUN) != 0);
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_SHOTGUN) != 0);
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_GRENADE) != 0);
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_LASER) != 0);
	EXPECT_TRUE((Hidden & CHARACTERFLAG_WEAPON_NINJA) != 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_INVINCIBLE), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_COLLISION_DISABLED), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_HAMMER_HIT_DISABLED), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_HOOK_HIT_DISABLED), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_GRENADE_HIT_DISABLED), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_SHOTGUN_HIT_DISABLED), 0);
	EXPECT_EQ((Hidden & CHARACTERFLAG_LASER_HIT_DISABLED), 0);

	// Fixed view: active weapon, ammo and every weapon inventory bit are hidden,
	// while non-weapon flags (invincible, collision/hit disables) are preserved.
	{
		int Weapon = WEAPON_HAMMER;
		int AmmoCount = -1;
		int Flags = Hidden | CHARACTERFLAG_INVINCIBLE | CHARACTERFLAG_COLLISION_DISABLED |
			CHARACTERFLAG_HAMMER_HIT_DISABLED | CHARACTERFLAG_HOOK_HIT_DISABLED;
		ApplyFixedViewWeaponSnapshot(false, &Weapon, &AmmoCount, &Flags);
		EXPECT_EQ(Weapon, -1);
		EXPECT_EQ(AmmoCount, -1);
		EXPECT_EQ((Flags & Hidden), 0);
		EXPECT_TRUE((Flags & CHARACTERFLAG_INVINCIBLE) != 0);
		EXPECT_TRUE((Flags & CHARACTERFLAG_COLLISION_DISABLED) != 0);
		EXPECT_TRUE((Flags & CHARACTERFLAG_HAMMER_HIT_DISABLED) != 0);
		EXPECT_TRUE((Flags & CHARACTERFLAG_HOOK_HIT_DISABLED) != 0);
	}

	// Walkable room: weapon, ammo and inventory flags pass through untouched.
	{
		int Weapon = WEAPON_GUN;
		int AmmoCount = -1;
		int Flags = CHARACTERFLAG_WEAPON_HAMMER | CHARACTERFLAG_WEAPON_GUN | CHARACTERFLAG_INVINCIBLE;
		ApplyFixedViewWeaponSnapshot(true, &Weapon, &AmmoCount, &Flags);
		EXPECT_EQ(Weapon, WEAPON_GUN);
		EXPECT_EQ(AmmoCount, -1);
		EXPECT_EQ(Flags, CHARACTERFLAG_WEAPON_HAMMER | CHARACTERFLAG_WEAPON_GUN | CHARACTERFLAG_INVINCIBLE);
	}

	// The two snapshot calls arrive separately: SnapCharacter passes only the
	// stock character, Snap passes only DDNetCharacter.
	{
		int Weapon = WEAPON_HAMMER;
		int AmmoCount = 0;
		ApplyFixedViewWeaponSnapshot(false, &Weapon, &AmmoCount, nullptr);
		EXPECT_EQ(Weapon, -1);
		EXPECT_EQ(AmmoCount, -1);

		int Flags = Hidden | CHARACTERFLAG_INVINCIBLE;
		ApplyFixedViewWeaponSnapshot(false, nullptr, nullptr, &Flags);
		EXPECT_EQ((Flags & Hidden), 0);
		EXPECT_TRUE((Flags & CHARACTERFLAG_INVINCIBLE) != 0);
	}
}

TEST(DouDizhuInteraction, CharacterSpawnAndWalkableInteractionRejectSpectatorsAndNonIngame)
{
	// Only an ingame, non-spectator, 0.6, 128-slot client may spawn a character.
	EXPECT_TRUE(CanSpawnControllerCharacter(true, false, false, true));
	EXPECT_FALSE(CanSpawnControllerCharacter(false, false, false, true));
	EXPECT_FALSE(CanSpawnControllerCharacter(true, true, false, true));
	EXPECT_FALSE(CanSpawnControllerCharacter(true, false, true, true));
	EXPECT_FALSE(CanSpawnControllerCharacter(true, false, false, false));

	// Only an ingame, non-spectator client inside a walkable flow keeps
	// physical collision, hook/hammer/gun hits and weapons.
	EXPECT_TRUE(IsWalkableCharacterInteraction(true, false, true));
	EXPECT_FALSE(IsWalkableCharacterInteraction(true, false, false));
	EXPECT_FALSE(IsWalkableCharacterInteraction(false, false, true));
	EXPECT_FALSE(IsWalkableCharacterInteraction(true, true, true));
	EXPECT_FALSE(IsWalkableCharacterInteraction(false, true, true));
	EXPECT_FALSE(IsWalkableCharacterInteraction(false, false, false));
}

TEST(DouDizhuInteraction, ItemWheelHoverStateMachine)
{
	bool aOccupied[TABLE_SEATS] = {true, true, true};
	bool aBots[TABLE_SEATS] = {false, false, false};
	bool aHandoffs[TABLE_SEATS] = {false, false, false};
	int aClients[TABLE_SEATS] = {10, 11, 12};
	CVisualIdentity aIdentities[TABLE_SEATS];
	for(int Seat = 0; Seat < TABLE_SEATS; Seat++)
	{
		aIdentities[Seat].m_Valid = true;
		str_format(aIdentities[Seat].m_aName, sizeof(aIdentities[Seat].m_aName), "P%d", Seat);
	}
	CSpectatorVisual aSpectators[CVisualId::SPECTATORS_SHOWN];
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		aSpectators[Index].m_ClientId = 20 + Index;
		aSpectators[Index].m_Identity.m_Valid = true;
		str_format(aSpectators[Index].m_Identity.m_aName, sizeof(aSpectators[Index].m_Identity.m_aName), "W%d", Index);
	}
	int SpectatorCount = CVisualId::SPECTATORS_SHOWN;
	float RightX = 0.0f, RightY = 0.0f;
	CLayout::SeatOffset(1, &RightX, &RightY);
	float Slot2X = 0.0f, Slot2Y = 0.0f;
	CLayout::SpectatorOffset(2, &Slot2X, &Slot2Y);

	CItemWheelState Wheel;
	const auto Step = [&](int Tick, bool Allowed, float X, float Y) {
		StepItemWheelHover(Wheel, Tick, Allowed, 0, 3, 100, X, Y, aOccupied, aClients, aBots, aHandoffs,
			aIdentities, aSpectators, SpectatorCount);
	};

	// Hovering a valid opponent opens the wheel immediately.
	Step(100, true, RightX, RightY);
	EXPECT_TRUE(Wheel.m_Active);
	EXPECT_EQ(Wheel.m_TargetKind, EItemTargetKind::SEAT);
	EXPECT_EQ(Wheel.m_TargetSeat, 1);
	EXPECT_EQ(Wheel.m_TargetSeatClient, 11);
	EXPECT_STREQ(Wheel.m_aTargetName, "P1");
	EXPECT_EQ(Wheel.m_LastHoverTick, 100);

	// Moving onto one of the two wheel options refreshes hover and does not switch.
	float EggX = 0.0f, EggY = 0.0f;
	CLayout::ItemWheelOptionOffset(false, RightX, RightY, 0, &EggX, &EggY);
	Step(110, true, EggX, EggY);
	EXPECT_TRUE(Wheel.m_Active);
	EXPECT_EQ(Wheel.m_TargetSeat, 1);
	EXPECT_EQ(Wheel.m_LastHoverTick, 110);

	// Hovering another valid target (a spectator) switches the wheel immediately.
	Step(120, true, Slot2X, Slot2Y);
	EXPECT_TRUE(Wheel.m_Active);
	EXPECT_EQ(Wheel.m_TargetKind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(Wheel.m_TargetClientId, 22);
	EXPECT_STREQ(Wheel.m_aTargetName, "W2");
	EXPECT_EQ(Wheel.m_LastHoverTick, 120);

	// Hovering the spectator wheel's tomato option refreshes the leave window.
	float TomatoX = 0.0f, TomatoY = 0.0f;
	CLayout::ItemWheelOptionOffset(true, Slot2X, Slot2Y, 1, &TomatoX, &TomatoY);
	Step(130, true, TomatoX, TomatoY);
	EXPECT_TRUE(Wheel.m_Active);
	EXPECT_EQ(Wheel.m_TargetClientId, 22);
	EXPECT_EQ(Wheel.m_LastHoverTick, 130);

	// Leaving target and options keeps the wheel open for 3 seconds, then closes it.
	Step(130 + ITEM_WHEEL_LEAVE_TICKS - 1, true, 0.0f, 1000.0f);
	EXPECT_TRUE(Wheel.m_Active);
	EXPECT_EQ(Wheel.m_LastHoverTick, 130);
	Step(130 + ITEM_WHEEL_LEAVE_TICKS, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);

	// Invalidation: the seat becomes empty.
	Step(300, true, RightX, RightY);
	ASSERT_TRUE(Wheel.m_Active);
	aOccupied[1] = false;
	Step(305, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	aOccupied[1] = true;

	// Invalidation: the seat owner client id changes.
	Step(310, true, RightX, RightY);
	ASSERT_TRUE(Wheel.m_Active);
	aClients[1] = 99;
	Step(315, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	aClients[1] = 11;

	// Invalidation: the seat turns into a bot or handoff after opening.
	Step(320, true, RightX, RightY);
	ASSERT_TRUE(Wheel.m_Active);
	aBots[1] = true;
	Step(325, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	aBots[1] = false;
	Step(330, true, RightX, RightY);
	ASSERT_TRUE(Wheel.m_Active);
	aHandoffs[1] = true;
	Step(335, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	aHandoffs[1] = false;

	// Invalidation: the spectator is renamed or drops out of the listed top-5.
	Step(340, true, Slot2X, Slot2Y);
	ASSERT_TRUE(Wheel.m_Active);
	str_copy(aSpectators[2].m_Identity.m_aName, "Renamed");
	Step(345, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	str_copy(aSpectators[2].m_Identity.m_aName, "W2");
	Step(350, true, Slot2X, Slot2Y);
	ASSERT_TRUE(Wheel.m_Active);
	SpectatorCount = 2;
	Step(355, true, 0.0f, 1000.0f);
	EXPECT_FALSE(Wheel.m_Active);
	SpectatorCount = CVisualId::SPECTATORS_SHOWN;

	// Invalidation: UI focus, dragging or leaving the table view clears immediately.
	Step(360, true, RightX, RightY);
	ASSERT_TRUE(Wheel.m_Active);
	Step(361, false, RightX, RightY);
	EXPECT_FALSE(Wheel.m_Active);
}

TEST(DouDizhuInteraction, ItemHitTargetClientIdOnlyMatchesHumanTarget)
{
	EXPECT_EQ(ResolveItemTargetClientId(1, -1, 7, false, false, true), 7);
	EXPECT_EQ(ResolveItemTargetClientId(1, -1, 7, true, false, true), -1);
	EXPECT_EQ(ResolveItemTargetClientId(1, -1, 7, false, true, true), -1);
	EXPECT_EQ(ResolveItemTargetClientId(1, -1, 7, false, false, false), -1);
	EXPECT_EQ(ResolveItemTargetClientId(0, 9, 4, false, false, true), 4);
	EXPECT_EQ(ResolveItemTargetClientId(0, 9, -1, true, false, true), -1);
	EXPECT_EQ(ResolveItemTargetClientId(-1, 12, -1, false, false, false), 12);
	EXPECT_EQ(ResolveItemTargetClientId(-1, -1, 5, false, false, true), -1);
}
