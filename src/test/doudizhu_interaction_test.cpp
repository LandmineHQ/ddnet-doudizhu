#include "test.h"

#include <game/server/doudizhu/bot.h>
#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/presentation.h>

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

	EItemKind Item = EItemKind::EGG;
	const char *pTarget = nullptr;
	EXPECT_TRUE(ParseItemCommand("ddz_item_egg seat", "ddz_item_", &Item, &pTarget));
	EXPECT_EQ(Item, EItemKind::EGG);
	EXPECT_STREQ(pTarget, "seat");
	EXPECT_TRUE(ParseItemCommand("ddz_item_tomato watcher", "ddz_item_", &Item, &pTarget));
	EXPECT_EQ(Item, EItemKind::TOMATO);
	EXPECT_STREQ(pTarget, "watcher");
	EXPECT_FALSE(ParseItemCommand("ddz_item_egg", "ddz_item_", &Item, &pTarget));
	EXPECT_FALSE(ParseItemCommand("ddz_item_unknown seat", "ddz_item_", &Item, &pTarget));
	EXPECT_FALSE(ParseItemCommand("egg seat", "ddz_item_", &Item, &pTarget));
}

TEST(DouDizhuInteraction, ItemTargetsRespectViewerRotationAndOverflow)
{
	CSpectatorVisual aSpectators[CVisualId::SPECTATORS_SHOWN];
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
	{
		aSpectators[Index].m_ClientId = 10 + Index;
	}
	float SeatX = 0.0f, SeatY = 0.0f;
	CLayout::SeatOffset(1, &SeatX, &SeatY);
	CItemTarget Target = ResolveItemTarget(-1, SeatX, SeatY, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SEAT);
	EXPECT_EQ(Target.m_Seat, 1);
	EXPECT_EQ(Target.m_ClientId, -1);

	float WatcherX = 0.0f, WatcherY = 0.0f;
	CLayout::SpectatorOffset(2, &WatcherX, &WatcherY);
	Target = ResolveItemTarget(-1, WatcherX, WatcherY, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(Target.m_ClientId, 12);

	// The overflow position is geometry only and must not resolve to a real watcher.
	float OverflowX = 0.0f, OverflowY = 0.0f;
	CLayout::SpectatorOffset(CVisualId::SPECTATOR_OVERFLOW, &OverflowX, &OverflowY);
	Target = ResolveItemTarget(-1, OverflowX, OverflowY, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(Target.m_Kind, EItemTargetKind::NONE);

	// A seated viewer cannot throw at a seat or watcher; its own avatar is the
	// delegate toggle handled by the controller before this resolver is called.
	Target = ResolveItemTarget(0, SeatX, SeatY, aSpectators, CVisualId::SPECTATORS_SHOWN);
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
	EXPECT_STREQ(ItemVoteToken(EItemKind::EGG), "ddz_item_egg");
	EXPECT_STREQ(ItemVoteToken(EItemKind::TOMATO), "ddz_item_tomato");
	EXPECT_STREQ(ItemSkinName(EItemKind::EGG), "ddz1_item_egg");
	EXPECT_STREQ(ItemSkinName(EItemKind::TOMATO), "ddz1_item_tomato");

	CSpectatorVisual aSpectators[CVisualId::SPECTATORS_SHOWN];
	for(int Index = 0; Index < CVisualId::SPECTATORS_SHOWN; Index++)
		aSpectators[Index].m_ClientId = 20 + Index;
	float WatcherX = 0.0f, WatcherY = 0.0f;
	CLayout::SpectatorOffset(1, &WatcherX, &WatcherY);
	const CItemTarget SeatedTarget = ResolveSeatedItemTarget(WatcherX, WatcherY, aSpectators, CVisualId::SPECTATORS_SHOWN);
	EXPECT_EQ(SeatedTarget.m_Kind, EItemTargetKind::SPECTATOR);
	EXPECT_EQ(SeatedTarget.m_ClientId, 21);
	float SeatX = 0.0f, SeatY = 0.0f;
	CLayout::SeatOffset(1, &SeatX, &SeatY);
	EXPECT_EQ(ResolveSeatedItemTarget(SeatX, SeatY, aSpectators, CVisualId::SPECTATORS_SHOWN).m_Kind, EItemTargetKind::NONE);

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
