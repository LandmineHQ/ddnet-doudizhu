#include "test.h"

#include <game/gamecore.h>
#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/bot_social.h>
#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/item_projectile.h>
#include <game/server/doudizhu/presentation.h>

#include <base/str.h>

#include <engine/shared/protocol.h>
#include <engine/shared/snapshot.h>
#include <generated/protocol.h>

#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <memory>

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
	EXPECT_EQ(EGG_PRICE, 0);
	EXPECT_EQ(TOMATO_PRICE, 0);
	EXPECT_EQ(ItemPrice(EItemKind::EGG), 0);
	EXPECT_EQ(ItemPrice(EItemKind::TOMATO), 0);
	EXPECT_STREQ(ItemToken(EItemKind::EGG), "egg");
	EXPECT_STREQ(ItemToken(EItemKind::TOMATO), "tomato");
	EXPECT_STREQ(ItemEnglishName(EItemKind::EGG), "egg");
	EXPECT_STREQ(ItemChineseName(EItemKind::TOMATO), "西红柿");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::EGG, ELanguage::EN), "");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::EGG, ELanguage::ZH), "");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::TOMATO, ELanguage::EN), "");
	EXPECT_STREQ(ItemPriceLabel(EItemKind::TOMATO, ELanguage::ZH), "");
}

TEST(DouDizhuInteraction, DelegateEffectRepeatsOnlyForDelegatedHumanSeat)
{
	EXPECT_TRUE(ShouldEmitDelegateEffect(true, false, false, 3, -1, 100));
	EXPECT_FALSE(ShouldEmitDelegateEffect(true, false, false, 3, 100, 100));
	EXPECT_FALSE(ShouldEmitDelegateEffect(true, false, false, 3, 100, 100 + DELEGATE_EFFECT_INTERVAL_TICKS - 1));
	EXPECT_TRUE(ShouldEmitDelegateEffect(true, false, false, 3, 100, 100 + DELEGATE_EFFECT_INTERVAL_TICKS));
	EXPECT_FALSE(ShouldEmitDelegateEffect(false, false, false, 3, 100, 100 + DELEGATE_EFFECT_INTERVAL_TICKS));
	EXPECT_FALSE(ShouldEmitDelegateEffect(true, true, false, 3, -1, 100));
	EXPECT_FALSE(ShouldEmitDelegateEffect(true, false, true, 3, -1, 100));
	EXPECT_FALSE(ShouldEmitDelegateEffect(true, false, false, -1, -1, 100));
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

TEST(DouDizhuInteraction, ItemProjectilePoolStableDisjointIdsAndEviction)
{
	const int Viewer = 0;
	bool aOccupied[MAX_CLIENTS] = {};
	for(int Client = 0; Client < 10; Client++)
		aOccupied[Client] = true;
	bool aAllowed[CVisualId::COUNT] = {};
	BuildAllowedVisualSlots(EVisualView::SEATED, Viewer, 3, aAllowed);
	int aVisualId[CVisualId::COUNT] = {};
	BuildVisualIdMapForSlots(aOccupied, aAllowed, Viewer, aVisualId, ViewProjectsPeople(EVisualView::SEATED));

	bool aReserved[MAX_CLIENTS] = {};
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		aReserved[Client] = aOccupied[Client];
	for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
	{
		if(aVisualId[Slot] >= 0 && aVisualId[Slot] < MAX_CLIENTS)
			aReserved[aVisualId[Slot]] = true;
	}
	// With 10 real players (0..9) and the SEATED UI slots (21..127), ids
	// 10..20 are the free gap.
	CItemProjectilePool Pool;
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		EXPECT_FALSE(Pool.Spawn(Index % 2, 1, -1, 2, -1, 100 + Index));
	EXPECT_EQ(Pool.ActiveCount(), CItemProjectilePool::MAX_ACTIVE);

	int aSnapIds[CItemProjectilePool::MAX_ACTIVE];
	Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
	bool aSeen[MAX_CLIENTS] = {};
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
	{
		const int Id = aSnapIds[Index];
		EXPECT_GE(Id, 10);
		EXPECT_LE(Id, 20);
		EXPECT_FALSE(aReserved[Id]);
		EXPECT_FALSE(aSeen[Id]);
		aSeen[Id] = true;
	}
	// Scanning downward puts the eight projectiles at 20..13, away from low ids.
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		EXPECT_EQ(aSnapIds[Index], 20 - Index);
	// Several flight ticks and a new player joining at 10 leave every
	// projectile on the same snapshot id (no flicker or rebind).
	for(int Tick = 101; Tick <= 115; Tick++)
	{
		aReserved[10] = true;
		Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
		for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
			EXPECT_EQ(aSnapIds[Index], 20 - Index);
	}

	// A new player takes projectile id 13: only that projectile moves away.
	aReserved[13] = true;
	Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
	{
		if(Index == 7)
		{
			EXPECT_EQ(aSnapIds[Index], 12);
		}
		else
		{
			EXPECT_EQ(aSnapIds[Index], 20 - Index);
		}
	}

	// Spawning a 9th projectile evicts the oldest one and reports its impact;
	// the replacement does not immediately reuse the old slot's bound id.
	CItemProjectileImpact Evicted;
	EXPECT_TRUE(Pool.Spawn(0, 2, -1, 1, -1, 150, &Evicted));
	EXPECT_EQ(Evicted.m_FromSeat, 1);
	EXPECT_EQ(Evicted.m_ToSeat, 2);
	Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
	EXPECT_EQ(aSnapIds[0], 11);
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
	{
		const int Id = aSnapIds[Index];
		EXPECT_GE(Id, 10);
		EXPECT_LE(Id, 20);
		EXPECT_FALSE(aReserved[Id]);
		EXPECT_NE(Id, 13);
	}

	// Expiry produces impacts and clears the slots whose flight reached 16 ticks.
	CItemProjectileImpact aImpacts[CItemProjectilePool::MAX_ACTIVE];
	const int Expired = Pool.Tick(107 + CItemProjectilePool::FLIGHT_TICKS, aImpacts, CItemProjectilePool::MAX_ACTIVE);
	EXPECT_EQ(Expired, CItemProjectilePool::MAX_ACTIVE - 1);
	EXPECT_EQ(aImpacts[0].m_ToSeat, 2);
	EXPECT_EQ(Pool.ActiveCount(), 1);
	Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
	EXPECT_EQ(aSnapIds[0], 11);
	for(int Index = 1; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		EXPECT_EQ(aSnapIds[Index], -1);

	// Crowding out every free id yields -1 instead of colliding or overflowing
	// MAX_CLIENTS; impacts still expire cleanly.
	bool aFull[MAX_CLIENTS];
	for(bool &Slot : aFull)
		Slot = true;
	Pool.ResolveViewerSnapIds(Viewer, aFull, aSnapIds);
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		EXPECT_EQ(aSnapIds[Index], -1);
	EXPECT_EQ(Pool.Tick(150 + CItemProjectilePool::FLIGHT_TICKS, aImpacts, CItemProjectilePool::MAX_ACTIVE), 1);
	EXPECT_EQ(Pool.ActiveCount(), 0);

	// Spamming spawns and resolves never yields a duplicate or reserved id.
	Pool.Reset();
	for(int Iteration = 0; Iteration < 100; Iteration++)
	{
		Pool.Spawn(Iteration % 2, 1, -1, 2, -1, 200 + Iteration);
		Pool.ResolveViewerSnapIds(Viewer, aReserved, aSnapIds);
		bool aUsed[MAX_CLIENTS] = {};
		for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		{
			const int Id = aSnapIds[Index];
			if(Id < 0)
				continue;
			EXPECT_LT(Id, MAX_CLIENTS);
			EXPECT_FALSE(aReserved[Id]);
			EXPECT_FALSE(aUsed[Id]);
			aUsed[Id] = true;
		}
	}
}

TEST(DouDizhuInteraction, SnapshotDeltaZeroOnStationaryProjectionAndCrcMatchesWithProjectiles)
{
	// Two identical stationary frames must produce a zero-byte snapshot delta:
	// projected cards/buttons/avatars carry m_Tick = 0 and idle hook fields, so
	// the delta encoder skips their unchanged Character blocks entirely. All
	// large snapshot buffers live on the heap to stay within the Windows test
	// stack budget.
	auto pDelta = std::make_unique<CSnapshotDelta>();
	auto pBuilder = std::make_unique<CSnapshotBuilder>();
	auto pPrev = std::make_unique<CSnapshotBuffer>();
	auto pCur = std::make_unique<CSnapshotBuffer>();
	auto pUnpacked = std::make_unique<CSnapshotBuffer>();
	auto pDeltaBuf = std::make_unique<CSnapshotDeltaBuffer>();
	const int RealPlayers = 3;
	bool aOccupied[MAX_CLIENTS] = {};
	for(int Client = 0; Client < RealPlayers; Client++)
		aOccupied[Client] = true;
	bool aAllowed[CVisualId::COUNT] = {};
	BuildAllowedVisualSlots(EVisualView::SEATED, 0, 3, aAllowed);
	int aVisualId[CVisualId::COUNT] = {};
	BuildVisualIdMapForSlots(aOccupied, aAllowed, 0, aVisualId, ViewProjectsPeople(EVisualView::SEATED));

	auto BuildFrame = [&](int Tick, CSnapshotBuffer &Buffer, CItemProjectilePool &Pool, bool HasProjectiles, bool JoinOnThirteen) -> int {
		pBuilder->Init();
		auto EmitPlayer = [&](int Id, int X, int Y) {
			CNetObj_ClientInfo Info = {};
			StrToInts(Info.m_aName, std::size(Info.m_aName), "P");
			StrToInts(Info.m_aSkin, std::size(Info.m_aSkin), "default");
			pBuilder->NewItem(NETOBJTYPE_CLIENTINFO, Id, &Info, sizeof(Info));
			CNetObj_PlayerInfo PInfo = {};
			PInfo.m_ClientId = Id;
			PInfo.m_Team = TEAM_BLUE;
			pBuilder->NewItem(NETOBJTYPE_PLAYERINFO, Id, &PInfo, sizeof(PInfo));
			CNetObj_Character Ch = {};
			Ch.m_Tick = 0;
			Ch.m_X = X;
			Ch.m_Y = Y;
			Ch.m_Weapon = -1;
			pBuilder->NewItem(NETOBJTYPE_CHARACTER, Id, &Ch, sizeof(Ch));
			CNetObj_DDNetCharacter DCh = {};
			DCh.m_Flags = ProjectedCharacterFlags();
			DCh.m_StrongWeakId = Id;
			pBuilder->NewItem(NETOBJTYPE_DDNETCHARACTER, Id, &DCh, sizeof(DCh));
		};
		for(int Client = 0; Client < RealPlayers; Client++)
			EmitPlayer(Client, 100 + Client * 10, 100);
		if(JoinOnThirteen)
			EmitPlayer(13, 140, 100);

		bool aReserved[MAX_CLIENTS] = {};
		for(int Client = 0; Client < RealPlayers; Client++)
			aReserved[Client] = true;
		if(JoinOnThirteen)
			aReserved[13] = true;
		for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
		{
			if(aVisualId[Slot] >= 0 && aVisualId[Slot] < MAX_CLIENTS)
				aReserved[aVisualId[Slot]] = true;
		}

		// Simulated projection: every allowed SEATED slot emits the same four
		// objects with m_Tick = 0 (stationary cards, backs, buttons, avatars).
		for(int Slot = 0; Slot < CVisualId::COUNT; Slot++)
		{
			const int Id = aVisualId[Slot];
			if(Id < 0 || Id >= MAX_CLIENTS)
				continue;
			CNetObj_ClientInfo Info = {};
			StrToInts(Info.m_aSkin, std::size(Info.m_aSkin), "ddz1_back");
			pBuilder->NewItem(NETOBJTYPE_CLIENTINFO, Id, &Info, sizeof(Info));
			CNetObj_PlayerInfo PInfo = {};
			PInfo.m_ClientId = Id;
			PInfo.m_Team = TEAM_BLUE;
			pBuilder->NewItem(NETOBJTYPE_PLAYERINFO, Id, &PInfo, sizeof(PInfo));
			CNetObj_Character Ch;
			FillProjectedCharacter(Ch, 200 + Slot, 300, 0, 0, 0, EMOTE_NORMAL);
			pBuilder->NewItem(NETOBJTYPE_CHARACTER, Id, &Ch, sizeof(Ch));
			CNetObj_DDNetCharacter DCh = {};
			DCh.m_Flags = ProjectedCharacterFlags();
			DCh.m_StrongWeakId = Id;
			pBuilder->NewItem(NETOBJTYPE_DDNETCHARACTER, Id, &DCh, sizeof(DCh));
		}

		if(HasProjectiles)
		{
			int aSnapIds[CItemProjectilePool::MAX_ACTIVE];
			Pool.ResolveViewerSnapIds(0, aReserved, aSnapIds);
			for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
			{
				const int Id = aSnapIds[Index];
				if(Id < 0)
					continue;
				const CActiveItemProjectile &Proj = Pool.Slot(Index);
				if(!Proj.m_Active)
					continue;
				const int Elapsed = std::max(0, Tick - Proj.m_StartTick);
				CNetObj_ClientInfo Info = {};
				StrToInts(Info.m_aSkin, std::size(Info.m_aSkin), "ddz1_item_egg");
				pBuilder->NewItem(NETOBJTYPE_CLIENTINFO, Id, &Info, sizeof(Info));
				CNetObj_PlayerInfo PInfo = {};
				PInfo.m_ClientId = Id;
				PInfo.m_Team = TEAM_BLUE;
				pBuilder->NewItem(NETOBJTYPE_PLAYERINFO, Id, &PInfo, sizeof(PInfo));
				CNetObj_Character Ch;
				FillProjectedCharacter(Ch, 300 + Elapsed, 200 + Elapsed * 2, 0, 0, 0, EMOTE_NORMAL);
				pBuilder->NewItem(NETOBJTYPE_CHARACTER, Id, &Ch, sizeof(Ch));
				CNetObj_DDNetCharacter DCh = {};
				DCh.m_Flags = ProjectedCharacterFlags();
				DCh.m_StrongWeakId = Id;
				pBuilder->NewItem(NETOBJTYPE_DDNETCHARACTER, Id, &DCh, sizeof(DCh));
			}
		}
		return pBuilder->Finish(&Buffer);
	};

	CItemProjectilePool EmptyPool;
	BuildFrame(100, *pPrev, EmptyPool, false, false);
	BuildFrame(102, *pCur, EmptyPool, false, false);
	const int StationaryDelta = pDelta->CreateDelta(pPrev->AsSnapshot(), pCur->AsSnapshot(), pDeltaBuf.get());
	EXPECT_EQ(StationaryDelta, 0);

	// With 8 concurrent projectiles in flight, every frame must have unique
	// (Type, Id) keys and round-trip through CreateDelta + UnpackDelta with an
	// identical CRC, including a player joining on a bound projectile id.
	CItemProjectilePool Pool;
	for(int Index = 0; Index < CItemProjectilePool::MAX_ACTIVE; Index++)
		Pool.Spawn(Index % 2, 1, -1, 2, -1, 100);
	BuildFrame(100, *pPrev, Pool, true, false);
	for(int Step = 1; Step <= CItemProjectilePool::FLIGHT_TICKS; Step++)
	{
		const int Tick = 100 + Step;
		if(Tick == 100 + CItemProjectilePool::FLIGHT_TICKS)
			break;
		const bool JoinOnThirteen = Step >= 5;
		const int Size = BuildFrame(Tick, *pCur, Pool, true, JoinOnThirteen);
		EXPECT_GT(Size, 0);

		// Every (Type, Id) key in the server snapshot must be unique.
		std::map<int, int> Keys;
		for(int Index = 0; Index < pCur->AsSnapshot()->NumItems(); Index++)
		{
			const CSnapshotItem *pItem = pCur->AsSnapshot()->GetItem(Index);
			const int Key = (pItem->InternalType() << 16) | pItem->Id();
			EXPECT_EQ(Keys[Key], 0) << "duplicate snapshot key type=" << pItem->InternalType() << " id=" << pItem->Id();
			Keys[Key]++;
		}

		const int DeltaSize = pDelta->CreateDelta(pPrev->AsSnapshot(), pCur->AsSnapshot(), pDeltaBuf.get());
		EXPECT_GT(DeltaSize, 0);
		const int UnpackedSize = pDelta->UnpackDelta(pPrev->AsSnapshot(), pUnpacked.get(), pDeltaBuf->m_aData, DeltaSize);
		EXPECT_GE(UnpackedSize, 0);
		EXPECT_EQ(pUnpacked->AsSnapshot()->Crc(), pCur->AsSnapshot()->Crc());
		// Stationary cards/buttons/avatars and projectile identity blocks never
		// change; only the 8 moving projectile Character blocks update.
		if(Step != 5)
		{
			EXPECT_EQ(reinterpret_cast<const CSnapshotDelta::CData *>(pDeltaBuf->m_aData)->m_NumUpdateItems, CItemProjectilePool::MAX_ACTIVE);
		}
		*pPrev = *pCur;
	}

	// Expiry tick: all 8 projectiles vanish from the snapshot; the delta still
	// round-trips with matching CRC.
	CItemProjectileImpact aImpacts[CItemProjectilePool::MAX_ACTIVE];
	EXPECT_EQ(Pool.Tick(100 + CItemProjectilePool::FLIGHT_TICKS, aImpacts, CItemProjectilePool::MAX_ACTIVE), CItemProjectilePool::MAX_ACTIVE);
	BuildFrame(100 + CItemProjectilePool::FLIGHT_TICKS, *pCur, Pool, true, true);
	const int FinalDeltaSize = pDelta->CreateDelta(pPrev->AsSnapshot(), pCur->AsSnapshot(), pDeltaBuf.get());
	EXPECT_GT(FinalDeltaSize, 0);
	const int FinalUnpackedSize = pDelta->UnpackDelta(pPrev->AsSnapshot(), pUnpacked.get(), pDeltaBuf->m_aData, FinalDeltaSize);
	EXPECT_GE(FinalUnpackedSize, 0);
	EXPECT_EQ(pUnpacked->AsSnapshot()->Crc(), pCur->AsSnapshot()->Crc());
}

namespace
{
CCardList MakeSocialCards(std::initializer_list<int> Ranks)
{
	CCardList Cards;
	int aUsed[RANK_COUNT] = {};
	for(int Rank : Ranks)
	{
		if(Rank >= RANK_BLACK_JOKER)
		{
			Cards.push_back({static_cast<uint8_t>(Rank), static_cast<uint8_t>(SUIT_JOKER)});
			continue;
		}
		Cards.push_back({static_cast<uint8_t>(Rank), static_cast<uint8_t>(aUsed[Rank]++ % SUIT_COUNT)});
	}
	SortCards(Cards);
	return Cards;
}

CBotObservation MakeSocialObs(int Seat, int Landlord, const CCardList &Hand, int C0, int C1, int C2)
{
	CBotObservation Obs;
	Obs.m_Seat = Seat;
	Obs.m_SeatCount = 3;
	Obs.m_State = ESessionState::PLAYING;
	Obs.m_LandlordSeat = Landlord;
	Obs.m_Hand = Hand;
	Obs.m_aHandCounts[0] = C0;
	Obs.m_aHandCounts[1] = C1;
	Obs.m_aHandCounts[2] = C2;
	return Obs;
}
} // namespace

TEST(DouDizhuInteraction, BotSocialThrowsAtDisruptiveTeammateAndInterferingOpponent)
{
	CBotSocialController Social;
	Social.ResetHand(0x12345ULL);

	const bool aPureBot[MAX_SEATS] = {false, true, true, false};
	const EBotLevel aLevels[MAX_SEATS] = {EBotLevel::BASIC, EBotLevel::EXPERT, EBotLevel::ADVANCED, EBotLevel::BASIC};

	// Step 1: Farmer bot seat 1 leads a king.
	CBotObservation aObs[MAX_SEATS];
	aObs[1] = MakeSocialObs(1, 0, MakeSocialCards({RANK_THREE, RANK_FOUR, RANK_SEVEN, RANK_EIGHT, RANK_NINE}), 10, 5, 8);
	aObs[2] = MakeSocialObs(2, 0, MakeSocialCards({RANK_FIVE, RANK_SIX, RANK_TEN, RANK_JACK, RANK_QUEEN, RANK_ACE, RANK_TWO, RANK_TWO}), 10, 5, 8);

	CActionRecord LeadRec;
	LeadRec.m_Seat = 1;
	LeadRec.m_Type = EActionType::PLAY;
	LeadRec.m_Cards = MakeSocialCards({RANK_KING});
	Social.OnActionObserved(LeadRec, aObs, aPureBot, aLevels, 3, 100, nullptr);

	// Step 2: Teammate seat 2 overtakes seat 1's lead while still holding 7 cards -> seat 1 throws EGG at seat 2!
	aObs[1].m_aHandCounts[2] = 7;
	aObs[2].m_aHandCounts[2] = 7;
	CActionRecord OvertakeRec;
	OvertakeRec.m_Seat = 2;
	OvertakeRec.m_Type = EActionType::PLAY;
	OvertakeRec.m_Cards = MakeSocialCards({RANK_ACE});
	Social.OnActionObserved(OvertakeRec, aObs, aPureBot, aLevels, 3, 120, nullptr);

	std::vector<CBotSocialEvent> vEvents;
	// Reaction delay keeps events pending immediately on tick 120.
	Social.DrainDueEvents(120, vEvents);
	EXPECT_TRUE(vEvents.empty());

	Social.DrainDueEvents(180, vEvents);
	bool SawEggAtMate = false;
	bool SawEmoteFromSeat1 = false;
	for(const CBotSocialEvent &Ev : vEvents)
	{
		if(Ev.m_Kind == EBotSocialEventKind::THROW_ITEM && Ev.m_BotSeat == 1 &&
			Ev.m_TargetKind == EItemTargetKind::SEAT && Ev.m_TargetSeat == 2 && Ev.m_Item == EItemKind::EGG)
			SawEggAtMate = true;
		if(Ev.m_Kind == EBotSocialEventKind::EMOTICON && Ev.m_BotSeat == 1)
			SawEmoteFromSeat1 = true;
	}
	EXPECT_TRUE(SawEggAtMate);
	EXPECT_TRUE(SawEmoteFromSeat1);
	EXPECT_NE(Social.EyeEmote(1, 180), EMOTE_NORMAL);

	// Step 3: Opponent landlord (seat 0) plays a rocket after cooldown -> seat 2 throws TOMATO at landlord!
	CActionRecord RocketRec;
	RocketRec.m_Seat = 0;
	RocketRec.m_Type = EActionType::PLAY;
	RocketRec.m_Cards = MakeSocialCards({RANK_BLACK_JOKER, RANK_RED_JOKER});
	aObs[1].m_aHandCounts[0] = 8;
	aObs[2].m_aHandCounts[0] = 8;
	Social.OnActionObserved(RocketRec, aObs, aPureBot, aLevels, 3, 700, nullptr);

	Social.DrainDueEvents(760, vEvents);
	bool SawTomatoAtLandlord = false;
	for(const CBotSocialEvent &Ev : vEvents)
	{
		if(Ev.m_Kind == EBotSocialEventKind::THROW_ITEM && Ev.m_TargetKind == EItemTargetKind::SEAT &&
			Ev.m_TargetSeat == 0 && Ev.m_Item == EItemKind::TOMATO)
			SawTomatoAtLandlord = true;
	}
	EXPECT_TRUE(SawTomatoAtLandlord);
}

TEST(DouDizhuInteraction, BotSocialReactsAndRetaliatesWhenHitWithoutBotPingPong)
{
	// Bot-to-bot hit must NEVER schedule a retaliatory throw (prevents ping-pong loops).
	{
		CBotSocialController Social;
		Social.ResetHand(0xAAAABBBBULL);
		Social.OnBotHitByItem(1, EBotLevel::EXPERT, EItemKind::TOMATO, EItemTargetKind::SEAT, 2, -1, -1, true, 100);
		EXPECT_EQ(Social.EyeEmote(1, 100), EMOTE_ANGRY);
		std::vector<CBotSocialEvent> vEvents;
		Social.DrainDueEvents(200, vEvents);
		bool SawEmote = false;
		bool SawThrow = false;
		for(const CBotSocialEvent &Ev : vEvents)
		{
			if(Ev.m_Kind == EBotSocialEventKind::EMOTICON)
				SawEmote = true;
			if(Ev.m_Kind == EBotSocialEventKind::THROW_ITEM)
				SawThrow = true;
		}
		EXPECT_TRUE(SawEmote);
		EXPECT_FALSE(SawThrow);
	}

	// Spectator throwing a tomato at a bot can provoke a retaliatory throw back at that spectator.
	bool SawSpectatorRetaliation = false;
	for(uint64_t Seed = 1; Seed <= 20 && !SawSpectatorRetaliation; Seed++)
	{
		CBotSocialController Social;
		Social.ResetHand(Seed * 0x9E3779B97F4A7C15ULL);
		Social.OnBotHitByItem(2, EBotLevel::EXPERT, EItemKind::TOMATO, EItemTargetKind::SPECTATOR, -1, 17, 3, false, 300);
		std::vector<CBotSocialEvent> vEvents;
		Social.DrainDueEvents(400, vEvents);
		for(const CBotSocialEvent &Ev : vEvents)
		{
			if(Ev.m_Kind == EBotSocialEventKind::THROW_ITEM && Ev.m_BotSeat == 2 &&
				Ev.m_TargetKind == EItemTargetKind::SPECTATOR && Ev.m_TargetClientId == 17)
				SawSpectatorRetaliation = true;
		}
	}
	EXPECT_TRUE(SawSpectatorRetaliation);
}

TEST(DouDizhuInteraction, BotSocialEnforcesCooldownsCapsAndExcludesDelegatedHumans)
{
	CBotSocialController Social;
	Social.ResetHand(0x99887766ULL);

	// Seat 0 is a delegated human (IsPureBot == false): must NEVER schedule throws or bot emotes.
	const bool aPureBot[MAX_SEATS] = {false, true, false, false};
	const EBotLevel aLevels[MAX_SEATS] = {EBotLevel::EXPERT, EBotLevel::EXPERT, EBotLevel::BASIC, EBotLevel::BASIC};
	CBotObservation aObs[MAX_SEATS];
	aObs[0] = MakeSocialObs(0, 2, MakeSocialCards({RANK_THREE, RANK_FOUR, RANK_FIVE}), 3, 6, 8);
	aObs[1] = MakeSocialObs(1, 2, MakeSocialCards({RANK_SIX, RANK_SEVEN, RANK_EIGHT}), 3, 6, 8);

	// Repeated opponent rockets: seat 1 hits per-hand cap (MAX_THROWS_PER_HAND), seat 0 gets zero events.
	int Seat1Throws = 0;
	int Seat0Events = 0;
	for(int Round = 0; Round < 6; Round++)
	{
		const int Tick = 100 + Round * (CBotSocialController::THROW_COOLDOWN_TICKS + 100);
		CActionRecord Bomb;
		Bomb.m_Seat = 2;
		Bomb.m_Type = EActionType::PLAY;
		Bomb.m_Cards = MakeSocialCards({RANK_BLACK_JOKER, RANK_RED_JOKER});
		Social.OnActionObserved(Bomb, aObs, aPureBot, aLevels, 3, Tick, nullptr);

		std::vector<CBotSocialEvent> vEvents;
		Social.DrainDueEvents(Tick + 80, vEvents);
		for(const CBotSocialEvent &Ev : vEvents)
		{
			if(Ev.m_BotSeat == 0)
				Seat0Events++;
			if(Ev.m_BotSeat == 1 && Ev.m_Kind == EBotSocialEventKind::THROW_ITEM)
				Seat1Throws++;
		}
	}
	EXPECT_EQ(Seat0Events, 0);
	EXPECT_EQ(Seat1Throws, CBotSocialController::MAX_THROWS_PER_HAND);
	EXPECT_EQ(Social.ThrowsUsed(1), CBotSocialController::MAX_THROWS_PER_HAND);

	// Eye emote expires back to EMOTE_NORMAL after duration.
	const int FarTick = 10000;
	EXPECT_EQ(Social.EyeEmote(1, FarTick), EMOTE_NORMAL);

	// Hand settlement triggers happy emote for winning bot and clears cleanly on ClearSeat.
	CSettleResult Settle;
	Settle.m_Valid = true;
	Settle.m_LandlordSeat = 2;
	Settle.m_LandlordWon = false;
	Settle.m_WinnerSeat = 1;
	Social.OnHandSettled(Settle, aPureBot, aLevels, 3, FarTick);
	EXPECT_EQ(Social.EyeEmote(1, FarTick + 20), EMOTE_HAPPY);
	EXPECT_EQ(Social.EyeEmote(0, FarTick + 20), EMOTE_NORMAL);
	Social.ClearSeat(1);
	EXPECT_EQ(Social.EyeEmote(1, FarTick + 20), EMOTE_NORMAL);
	EXPECT_EQ(Social.PendingCount(), 0u);
}
