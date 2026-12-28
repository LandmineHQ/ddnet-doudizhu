#include <base/str.h>

#include <engine/server/databases/connection.h>
#include <engine/server/databases/connection_pool.h>
#include <engine/shared/protocol.h>

#include <game/server/doudizhu/interaction.h>
#include <game/server/doudizhu/points.h>
#include <game/server/doudizhu/session.h>

#include <gtest/gtest.h>

#include <climits>
#include <cstdint>
#include <memory>

using namespace doudizhu;

namespace
{
// One in-memory database with the bean tables. A connection per test keeps the
// cases independent, and `:memory:` means no file is left behind.
class CPointsDb
{
public:
	CPointsDb()
	{
		m_pConn = CreateSqliteConnection(":memory:", true);
		EXPECT_NE(m_pConn, nullptr);
		if(m_pConn != nullptr)
			EXPECT_TRUE(m_pConn->Connect(m_aError, sizeof(m_aError))) << m_aError;
	}

	~CPointsDb()
	{
		if(m_pConn != nullptr)
			m_pConn->Disconnect();
	}

	IDbConnection *Conn() { return m_pConn.get(); }
	char *Error() { return m_aError; }
	int ErrorSize() const { return sizeof(m_aError); }

	// Runs one statement without bind parameters.
	bool Exec(const char *pStmt)
	{
		if(!m_pConn->PrepareStatement(pStmt, m_aError, sizeof(m_aError)))
			return false;
		int Updated = 0;
		return m_pConn->ExecuteUpdate(&Updated, m_aError, sizeof(m_aError));
	}

	int64_t ReadPoints(const char *pName, bool *pFound)
	{
		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "SELECT Points FROM %s_ddz_points WHERE Name=?", m_pConn->GetPrefix());
		if(!m_pConn->PrepareStatement(aBuf, m_aError, sizeof(m_aError)))
			return 0;
		m_pConn->BindString(1, pName);
		bool End = true;
		if(!m_pConn->Step(&End, m_aError, sizeof(m_aError)))
			return 0;
		*pFound = !End;
		return *pFound ? m_pConn->GetInt64(1) : 0;
	}

	int CountRows(const char *pTable)
	{
		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "SELECT COUNT(*) FROM %s_%s", m_pConn->GetPrefix(), pTable);
		if(!m_pConn->PrepareStatement(aBuf, m_aError, sizeof(m_aError)))
			return -1;
		bool End = true;
		if(!m_pConn->Step(&End, m_aError, sizeof(m_aError)))
			return -1;
		return End ? -1 : m_pConn->GetInt(1);
	}

private:
	std::unique_ptr<IDbConnection> m_pConn;
	char m_aError[256] = "";
};

CPointsSettlement MakeSettlement(const char *pHandId, const char *pNameA, int DeltaA, const char *pNameB, int DeltaB)
{
	CPointsSettlement Settlement;
	str_copy(Settlement.m_aHandId, pHandId);
	if(pNameA != nullptr)
	{
		str_copy(Settlement.m_aEntries[Settlement.m_Count].m_aName, pNameA);
		Settlement.m_aEntries[Settlement.m_Count].m_Delta = DeltaA;
		Settlement.m_Count++;
	}
	if(pNameB != nullptr)
	{
		str_copy(Settlement.m_aEntries[Settlement.m_Count].m_aName, pNameB);
		Settlement.m_aEntries[Settlement.m_Count].m_Delta = DeltaB;
		Settlement.m_Count++;
	}
	return Settlement;
}

// The result structs derive from ISqlResult, which holds an atomic flag and is
// therefore not copyable. These plain copies hold what the tests assert on.
struct CWriteOutcome
{
	bool m_Success = false;
	bool m_NormalCommitted = false;
	int64_t m_aPoints[MAX_SEATS] = {};
	bool m_aValid[MAX_SEATS] = {};
};

struct CLoadOutcome
{
	bool m_Success = false;
	bool m_Found = false;
	int64_t m_Points = 0;
};

struct CQueryOutcome
{
	bool m_Success = false;
	bool m_Found = false;
	int64_t m_Points = 0;
	int m_Rank = 0;
};

// Writes one hand through the same worker the server uses. The result carries the
// totals the worker read back, which is what the cache takes.
bool WriteHand(CPointsDb &Db, const CPointsSettlement &Settlement, CWriteOutcome *pOutcome, Write Phase = Write::NORMAL,
	const CItemPurchaseMetadata *pItem = nullptr, bool *pItemCommitted = nullptr, int64_t *pItemPoints = nullptr)
{
	auto pShared = std::make_shared<CPointsWriteResult>();
	CPointsWriteRequest Request(pShared);
	Request.m_Settlement = Settlement;
	if(pItem != nullptr)
		Request.m_Item = *pItem;
	const bool Success = CPoints::WriteSettlement(Db.Conn(), &Request, Phase, Db.Error(), Db.ErrorSize());
	if(pItemCommitted != nullptr)
		*pItemCommitted = pShared->m_ItemCommitted;
	if(pItemPoints != nullptr)
		*pItemPoints = pShared->m_ItemPoints;
	if(pOutcome != nullptr)
	{
		pOutcome->m_Success = Success;
		pOutcome->m_NormalCommitted = pShared->m_NormalCommitted;
		for(int i = 0; i < MAX_SEATS; i++)
		{
			pOutcome->m_aPoints[i] = pShared->m_aPoints[i];
			pOutcome->m_aValid[i] = pShared->m_aValid[i];
		}
	}
	return Success;
}

bool LoadName(CPointsDb &Db, const char *pName, CLoadOutcome *pOutcome)
{
	auto pShared = std::make_shared<CPointsLoadResult>();
	CPointsLoadRequest Request(pShared);
	str_copy(Request.m_aName, pName);
	const bool Success = CPoints::LoadPlayer(Db.Conn(), &Request, Db.Error(), Db.ErrorSize());
	pOutcome->m_Success = Success;
	pOutcome->m_Found = pShared->m_Found;
	pOutcome->m_Points = pShared->m_Points;
	return Success;
}

bool QueryName(CPointsDb &Db, const char *pName, CQueryOutcome *pOutcome,
	EPointsQueryKind Kind = EPointsQueryKind::RANK)
{
	auto pShared = std::make_shared<CPointsQueryResult>();
	CPointsQueryRequest Request(pShared);
	Request.m_Kind = Kind;
	str_copy(Request.m_aName, pName);
	const bool Success = CPoints::QueryPlayer(Db.Conn(), &Request, Db.Error(), Db.ErrorSize());
	pOutcome->m_Success = Success;
	pOutcome->m_Found = pShared->m_Found;
	pOutcome->m_Points = pShared->m_Points;
	pOutcome->m_Rank = pShared->m_Rank;
	return Success;
}
} // namespace

TEST(DouDizhuPoints, DisplayClampKeepsStoredValueExact)
{
	EXPECT_EQ(ClampPointsForDisplay(0), 0);
	EXPECT_EQ(ClampPointsForDisplay(-998), -998);
	EXPECT_EQ(ClampPointsForDisplay(POINTS_DISPLAY_MIN), POINTS_DISPLAY_MIN);
	EXPECT_EQ(ClampPointsForDisplay(POINTS_DISPLAY_MIN - 1), POINTS_DISPLAY_MIN);
	EXPECT_EQ(ClampPointsForDisplay(INT64_MIN), POINTS_DISPLAY_MIN);
	EXPECT_EQ(ClampPointsForDisplay(POINTS_DISPLAY_MAX), POINTS_DISPLAY_MAX);
	EXPECT_EQ(ClampPointsForDisplay(POINTS_DISPLAY_MAX + 1), POINTS_DISPLAY_MAX);
	EXPECT_EQ(ClampPointsForDisplay(INT64_MAX), POINTS_DISPLAY_MAX);
}

TEST(DouDizhuPoints, EnsuresItsOwnTables)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << "second call has to be a no-op: " << Db.Error();
	EXPECT_GE(Db.CountRows("ddz_points"), 0);
	EXPECT_GE(Db.CountRows("ddz_hands"), 0);
	EXPECT_GE(Db.CountRows("ddz_hands_backup"), 0);
}

TEST(DouDizhuPoints, LoadOfAnUnknownNameIsZero)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CLoadOutcome Result;
	ASSERT_TRUE(LoadName(Db, "nobody", &Result)) << Db.Error();
	EXPECT_FALSE(Result.m_Found);
	EXPECT_EQ(Result.m_Points, 0);
}

TEST(DouDizhuPoints, SettlementAccumulatesAndAcceptsNegativeDeltas)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();

	CWriteOutcome First;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "alice", 40, "bob", -40), &First)) << Db.Error();

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 40);
	EXPECT_TRUE(Found);
	EXPECT_EQ(Db.ReadPoints("bob", &Found), -40);
	EXPECT_TRUE(Found);

	CWriteOutcome Second;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-2", "alice", -90, "bob", 90), &Second)) << Db.Error();
	EXPECT_EQ(Db.ReadPoints("alice", &Found), -50);
	EXPECT_EQ(Db.ReadPoints("bob", &Found), 50);
}

TEST(DouDizhuPoints, NamesAreExactSoCaseIsNotMerged)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome Result;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "Alice", 10, "alice", -10), &Result)) << Db.Error();

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("Alice", &Found), 10);
	EXPECT_EQ(Db.ReadPoints("alice", &Found), -10);
}

TEST(DouDizhuPoints, ReplayingTheSameHandDoesNotCreditTwice)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	const CPointsSettlement Settlement = MakeSettlement("hand-1", "alice", 30, "bob", -30);

	CWriteOutcome First;
	ASSERT_TRUE(WriteHand(Db, Settlement, &First)) << Db.Error();
	CWriteOutcome Replay;
	ASSERT_TRUE(WriteHand(Db, Settlement, &Replay)) << Db.Error();

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 30);
	EXPECT_EQ(Db.ReadPoints("bob", &Found), -30);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 2);
}

TEST(DouDizhuPoints, ReplayingWithADifferentDeltaFailsAndLeavesTheTotal)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome First;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "alice", 30, nullptr, 0), &First)) << Db.Error();

	CWriteOutcome Conflict;
	EXPECT_FALSE(WriteHand(Db, MakeSettlement("hand-1", "alice", 999, nullptr, 0), &Conflict));
	EXPECT_FALSE(Conflict.m_NormalCommitted);

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 30);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 1);
}

TEST(DouDizhuPoints, AConflictInTheSecondEntryRollsBackTheWholeHand)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome First;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "alice", 30, nullptr, 0), &First)) << Db.Error();

	// The first entry of this hand is new, the second one conflicts with the
	// stored delta of an existing hand id (alice already settled hand-1 with
	// +30). Neither may be applied.
	CWriteOutcome Failed;
	EXPECT_FALSE(WriteHand(Db, MakeSettlement("hand-1", "bob", -30, "alice", -30), &Failed));
	EXPECT_FALSE(Failed.m_NormalCommitted);

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("bob", &Found), 0);
	EXPECT_FALSE(Found);
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 30);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 1);
}

TEST(DouDizhuPoints, BackupPhaseNeverTouchesTheTotals)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	const CPointsSettlement Settlement = MakeSettlement("hand-1", "alice", 30, "bob", -30);

	CWriteOutcome Backup;
	ASSERT_TRUE(WriteHand(Db, Settlement, &Backup, Write::BACKUP_FIRST)) << Db.Error();

	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 0);
	EXPECT_FALSE(Found);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 0);
	EXPECT_EQ(Db.CountRows("ddz_hands_backup"), 2);

	// Still not a credit: the backup is an intent, not a balance change.
	EXPECT_EQ(Db.ReadPoints("bob", &Found), 0);
}

TEST(DouDizhuPoints, SuccessfulNormalWriteRemovesTheBackupCopy)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	const CPointsSettlement Settlement = MakeSettlement("hand-1", "alice", 30, "bob", -30);

	ASSERT_TRUE(WriteHand(Db, Settlement, nullptr, Write::BACKUP_FIRST)) << Db.Error();
	EXPECT_EQ(Db.CountRows("ddz_hands_backup"), 2);

	CWriteOutcome Normal;
	ASSERT_TRUE(WriteHand(Db, Settlement, &Normal, Write::NORMAL)) << Db.Error();
	EXPECT_TRUE(Normal.m_NormalCommitted);

	CWriteOutcome Cleanup;
	ASSERT_TRUE(WriteHand(Db, Settlement, &Cleanup, Write::NORMAL_SUCCEEDED)) << Db.Error();
	EXPECT_EQ(Db.CountRows("ddz_hands_backup"), 0);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 2);
}

TEST(DouDizhuPoints, FailedNormalWriteKeepsTheBackupCopy)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	const CPointsSettlement Settlement = MakeSettlement("hand-1", "alice", 30, nullptr, 0);

	ASSERT_TRUE(WriteHand(Db, Settlement, nullptr, Write::BACKUP_FIRST)) << Db.Error();
	ASSERT_TRUE(WriteHand(Db, Settlement, nullptr, Write::NORMAL_FAILED)) << Db.Error();

	// The retained row is the only record of the hand, and it must not have been
	// moved into the main ledger or the totals.
	EXPECT_EQ(Db.CountRows("ddz_hands_backup"), 1);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 0);
	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 0);
	EXPECT_FALSE(Found);
}

TEST(DouDizhuPoints, TotalsSaturateInsteadOfWrapping)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	char aBuf[256];
	int Updated = 0;
	str_format(aBuf, sizeof(aBuf), "INSERT INTO %s_ddz_points(Name, Points) VALUES (?, ?)", Db.Conn()->GetPrefix());
	ASSERT_TRUE(Db.Conn()->PrepareStatement(aBuf, Db.Error(), Db.ErrorSize())) << Db.Error();
	Db.Conn()->BindString(1, "rich");
	Db.Conn()->BindInt64(2, INT64_MAX - 5);
	ASSERT_TRUE(Db.Conn()->ExecuteUpdate(&Updated, Db.Error(), Db.ErrorSize())) << Db.Error();
	str_format(aBuf, sizeof(aBuf), "INSERT INTO %s_ddz_points(Name, Points) VALUES (?, ?)", Db.Conn()->GetPrefix());
	ASSERT_TRUE(Db.Conn()->PrepareStatement(aBuf, Db.Error(), Db.ErrorSize())) << Db.Error();
	Db.Conn()->BindString(1, "poor");
	Db.Conn()->BindInt64(2, INT64_MIN + 5);
	ASSERT_TRUE(Db.Conn()->ExecuteUpdate(&Updated, Db.Error(), Db.ErrorSize())) << Db.Error();

	// A win near the top clamps at the maximum instead of wrapping around.
	CWriteOutcome Up;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "rich", 100, nullptr, 0), &Up)) << Db.Error();
	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("rich", &Found), INT64_MAX);
	EXPECT_TRUE(Found);
	EXPECT_TRUE(Up.m_aValid[0]);
	EXPECT_EQ(Up.m_aPoints[0], INT64_MAX);

	// The same clamp applies at the other end: a loss near the bottom clamps at
	// the minimum instead of wrapping into a large positive total.
	CWriteOutcome Down;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-2", "poor", -100, nullptr, 0), &Down)) << Db.Error();
	EXPECT_EQ(Db.ReadPoints("poor", &Found), INT64_MIN);
	EXPECT_TRUE(Found);
	EXPECT_TRUE(Down.m_aValid[0]);
	EXPECT_EQ(Down.m_aPoints[0], INT64_MIN);
}

TEST(DouDizhuPoints, QueryReportsRankWithTiesSharingAPosition)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome Result;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "top", 100, "mid", 50), &Result)) << Db.Error();
	CWriteOutcome Second;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-2", nullptr, 0, "tie", 50), &Second)) << Db.Error();

	CQueryOutcome Top;
	ASSERT_TRUE(QueryName(Db, "top", &Top)) << Db.Error();
	EXPECT_TRUE(Top.m_Found);
	EXPECT_EQ(Top.m_Points, 100);
	EXPECT_EQ(Top.m_Rank, 1);

	// Two players with 50 are both second, because one player is ahead of them.
	CQueryOutcome Mid;
	ASSERT_TRUE(QueryName(Db, "mid", &Mid)) << Db.Error();
	EXPECT_TRUE(Mid.m_Found);
	EXPECT_EQ(Mid.m_Rank, 2);
	CQueryOutcome Tie;
	ASSERT_TRUE(QueryName(Db, "tie", &Tie)) << Db.Error();
	EXPECT_EQ(Tie.m_Points, 50);
	EXPECT_EQ(Tie.m_Rank, 2);
}

TEST(DouDizhuPoints, QueryPointsReturnsExactBeansWithoutScanningRank)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome Result;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "top", 100, "other", -20), &Result)) << Db.Error();

	CQueryOutcome Top;
	ASSERT_TRUE(QueryName(Db, "top", &Top, EPointsQueryKind::POINTS)) << Db.Error();
	EXPECT_TRUE(Top.m_Found);
	EXPECT_EQ(Top.m_Points, 100);
	EXPECT_EQ(Top.m_Rank, 0);

	CQueryOutcome Other;
	ASSERT_TRUE(QueryName(Db, "other", &Other, EPointsQueryKind::POINTS)) << Db.Error();
	EXPECT_TRUE(Other.m_Found);
	EXPECT_EQ(Other.m_Points, -20);
	EXPECT_EQ(Other.m_Rank, 0);
}

TEST(DouDizhuPoints, ParsesPointsAndRankChatCommands)
{
	EPointsQueryKind Kind = EPointsQueryKind::RANK;
	char aTarget[MAX_NAME_LENGTH];
	bool TooLong = true;

	ASSERT_TRUE(ParsePointsChatCommand("points", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::POINTS);
	EXPECT_STREQ(aTarget, "");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("POINTS   ", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::POINTS);
	EXPECT_STREQ(aTarget, "");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("points   Alice  ", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::POINTS);
	EXPECT_STREQ(aTarget, "Alice");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("points\tAlice Bob", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::POINTS);
	EXPECT_STREQ(aTarget, "Alice Bob");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("rank", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::RANK);
	EXPECT_STREQ(aTarget, "");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("RANK  bob\t", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::RANK);
	EXPECT_STREQ(aTarget, "bob");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("points 123456789012345", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::POINTS);
	EXPECT_STREQ(aTarget, "123456789012345");
	EXPECT_FALSE(TooLong);

	ASSERT_TRUE(ParsePointsChatCommand("rank 1234567890123456", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_EQ(Kind, EPointsQueryKind::RANK);
	EXPECT_STREQ(aTarget, "");
	EXPECT_TRUE(TooLong);

	EXPECT_FALSE(ParsePointsChatCommand(nullptr, &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_FALSE(ParsePointsChatCommand("", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_FALSE(ParsePointsChatCommand("pointsfoo", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_FALSE(ParsePointsChatCommand("pointslist alice", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_FALSE(ParsePointsChatCommand("rankteam alice", &Kind, aTarget, sizeof(aTarget), &TooLong));
	EXPECT_FALSE(ParsePointsChatCommand("rankfoo", &Kind, aTarget, sizeof(aTarget), &TooLong));
}

TEST(DouDizhuPoints, FormatsPointsAndRankMessagesSeparately)
{
	char aEn[256];
	char aZh[256];

	CPointsQueryResult PointsFound;
	PointsFound.m_Success = true;
	PointsFound.m_Kind = EPointsQueryKind::POINTS;
	PointsFound.m_Found = true;
	PointsFound.m_Points = 123456;
	str_copy(PointsFound.m_aName, "Alice");
	FormatPointsQueryMessage(PointsFound, aEn, sizeof(aEn), aZh, sizeof(aZh));
	EXPECT_STREQ(aEn, "Alice: 123456 beans");
	EXPECT_STREQ(aZh, "Alice：123456 欢乐豆");

	CPointsQueryResult RankFound;
	RankFound.m_Success = true;
	RankFound.m_Kind = EPointsQueryKind::RANK;
	RankFound.m_Found = true;
	RankFound.m_Rank = 3;
	str_copy(RankFound.m_aName, "Bob");
	FormatPointsQueryMessage(RankFound, aEn, sizeof(aEn), aZh, sizeof(aZh));
	EXPECT_STREQ(aEn, "Bob: rank #3");
	EXPECT_STREQ(aZh, "Bob：欢乐豆排名第 3");

	CPointsQueryResult PointsMissing;
	PointsMissing.m_Success = true;
	PointsMissing.m_Kind = EPointsQueryKind::POINTS;
	PointsMissing.m_Found = false;
	str_copy(PointsMissing.m_aName, "Ghost");
	FormatPointsQueryMessage(PointsMissing, aEn, sizeof(aEn), aZh, sizeof(aZh));
	EXPECT_STREQ(aEn, "Ghost has no Dou Dizhu beans yet.");
	EXPECT_STREQ(aZh, "Ghost 还没有欢乐豆记录。");

	CPointsQueryResult RankMissing;
	RankMissing.m_Success = true;
	RankMissing.m_Kind = EPointsQueryKind::RANK;
	RankMissing.m_Found = false;
	str_copy(RankMissing.m_aName, "Ghost");
	FormatPointsQueryMessage(RankMissing, aEn, sizeof(aEn), aZh, sizeof(aZh));
	EXPECT_STREQ(aEn, "Ghost has no Dou Dizhu rank yet.");
	EXPECT_STREQ(aZh, "Ghost 还没有斗地主排名。");

	CPointsQueryResult RankError;
	RankError.m_Success = false;
	RankError.m_Kind = EPointsQueryKind::RANK;
	FormatPointsQueryMessage(RankError, aEn, sizeof(aEn), aZh, sizeof(aZh));
	EXPECT_STREQ(aEn, "/rank is temporarily unavailable, try again in a moment.");
	EXPECT_STREQ(aZh, "/rank 暂时不可用，请稍后再试。");
}

TEST(DouDizhuPoints, QueryValidatesBindingPendingAndTargetLength)
{
	CPoints Points(nullptr);
	EXPECT_FALSE(Points.Query(0, 100, EPointsQueryKind::POINTS, "alice"));

	Points.Load(0, "alice", 100);
	EXPECT_FALSE(Points.Query(0, 100, EPointsQueryKind::RANK, "1234567890123456"));
	EXPECT_FALSE(Points.QueryPending(0));

	EXPECT_TRUE(Points.Query(0, 100, EPointsQueryKind::RANK, "bob"));
	EXPECT_TRUE(Points.QueryPending(0));
	EXPECT_FALSE(Points.Query(0, 200, EPointsQueryKind::POINTS, "carol"));
}

TEST(DouDizhuPoints, QueryOfAnUnknownNameIsNotFound)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CQueryOutcome Result;
	ASSERT_TRUE(QueryName(Db, "ghost", &Result)) << Db.Error();
	EXPECT_FALSE(Result.m_Found);
	EXPECT_EQ(Result.m_Points, 0);
	EXPECT_EQ(Result.m_Rank, 0);
}

TEST(DouDizhuPoints, TheRacePointsTableIsNotTouched)
{
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	char aBuf[256];
	str_format(aBuf, sizeof(aBuf), "INSERT INTO %s_points(Name, Points) VALUES (?, ?)", Db.Conn()->GetPrefix());
	ASSERT_TRUE(Db.Conn()->PrepareStatement(aBuf, Db.Error(), Db.ErrorSize())) << Db.Error();
	Db.Conn()->BindString(1, "racer");
	Db.Conn()->BindInt(2, 7);
	int Updated = 0;
	ASSERT_TRUE(Db.Conn()->ExecuteUpdate(&Updated, Db.Error(), Db.ErrorSize())) << Db.Error();

	CWriteOutcome Result;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "racer", 500, nullptr, 0), &Result)) << Db.Error();

	char aCheck[256];
	str_format(aCheck, sizeof(aCheck), "SELECT Points FROM %s_points WHERE Name=?", Db.Conn()->GetPrefix());
	ASSERT_TRUE(Db.Conn()->PrepareStatement(aCheck, Db.Error(), Db.ErrorSize())) << Db.Error();
	Db.Conn()->BindString(1, "racer");
	bool End = true;
	ASSERT_TRUE(Db.Conn()->Step(&End, Db.Error(), Db.ErrorSize())) << Db.Error();
	ASSERT_FALSE(End);
	EXPECT_EQ(Db.Conn()->GetInt(1), 7);
}

TEST(DouDizhuPoints, ItemPurchaseDeductsAndAllowsNegativeBalance)
{
	constexpr int TEST_ITEM_PRICE_SMALL = 10;
	constexpr int TEST_ITEM_PRICE_LARGE = 25;
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome Hand;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "buyer", 5, nullptr, 0), &Hand)) << Db.Error();

	CPointsSettlement Egg;
	str_copy(Egg.m_aHandId, "item-nonce-0-1");
	Egg.m_Count = 1;
	str_copy(Egg.m_aEntries[0].m_aName, "buyer");
	Egg.m_aEntries[0].m_Delta = -TEST_ITEM_PRICE_SMALL;
	CItemPurchaseMetadata EggMeta;
	EggMeta.m_Item = true;
	EggMeta.m_ClientId = 0;
	EggMeta.m_ItemKind = static_cast<int>(EItemKind::EGG);
	EggMeta.m_Price = TEST_ITEM_PRICE_SMALL;
	EggMeta.m_TargetSeat = 1;
	str_copy(EggMeta.m_aTargetName, "opponent");
	str_copy(EggMeta.m_aKey, "item-nonce-0-1");
	bool Committed = false;
	int64_t Points = 0;
	CWriteOutcome EggWrite;
	ASSERT_TRUE(WriteHand(Db, Egg, &EggWrite, Write::NORMAL, &EggMeta, &Committed, &Points)) << Db.Error();
	EXPECT_TRUE(Committed);
	EXPECT_EQ(Points, 5 - TEST_ITEM_PRICE_SMALL);
	EXPECT_EQ(EggWrite.m_aPoints[0], 5 - TEST_ITEM_PRICE_SMALL);

	CPointsSettlement Tomato;
	str_copy(Tomato.m_aHandId, "item-nonce-0-2");
	Tomato.m_Count = 1;
	str_copy(Tomato.m_aEntries[0].m_aName, "buyer");
	Tomato.m_aEntries[0].m_Delta = -TEST_ITEM_PRICE_LARGE;
	CItemPurchaseMetadata TomatoMeta = EggMeta;
	TomatoMeta.m_ItemKind = static_cast<int>(EItemKind::TOMATO);
	TomatoMeta.m_Price = TEST_ITEM_PRICE_LARGE;
	str_copy(TomatoMeta.m_aKey, "item-nonce-0-2");
	CWriteOutcome TomatoWrite;
	ASSERT_TRUE(WriteHand(Db, Tomato, &TomatoWrite, Write::NORMAL, &TomatoMeta, &Committed, &Points)) << Db.Error();
	EXPECT_TRUE(Committed);
	EXPECT_EQ(Points, 5 - TEST_ITEM_PRICE_SMALL - TEST_ITEM_PRICE_LARGE);
	EXPECT_LT(Points, 0);
	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("buyer", &Found), 5 - TEST_ITEM_PRICE_SMALL - TEST_ITEM_PRICE_LARGE);
	EXPECT_TRUE(Found);
}

TEST(DouDizhuPoints, ReplayedItemKeyDoesNotDeductTwiceAndHandKeysAreIndependent)
{
	constexpr int TEST_ITEM_PRICE_SMALL = 10;
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CWriteOutcome Hand;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "alice", 100, nullptr, 0), &Hand)) << Db.Error();

	CPointsSettlement Item;
	str_copy(Item.m_aHandId, "item-key");
	Item.m_Count = 1;
	str_copy(Item.m_aEntries[0].m_aName, "alice");
	Item.m_aEntries[0].m_Delta = -TEST_ITEM_PRICE_SMALL;
	CItemPurchaseMetadata Meta;
	Meta.m_Item = true;
	Meta.m_ClientId = 0;
	Meta.m_ItemKind = static_cast<int>(EItemKind::EGG);
	Meta.m_Price = TEST_ITEM_PRICE_SMALL;
	str_copy(Meta.m_aKey, "item-key");
	CWriteOutcome First;
	bool Committed = false;
	int64_t Points = 0;
	ASSERT_TRUE(WriteHand(Db, Item, &First, Write::NORMAL, &Meta, &Committed, &Points)) << Db.Error();
	EXPECT_TRUE(Committed);
	EXPECT_EQ(Points, 90);

	// Replaying the same purchase key must return the authoritative total and
	// must not subtract the price again.
	CWriteOutcome Replay;
	ASSERT_TRUE(WriteHand(Db, Item, &Replay, Write::NORMAL, &Meta, &Committed, &Points)) << Db.Error();
	EXPECT_TRUE(Committed);
	EXPECT_EQ(Points, 90);
	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 90);

	// The hand ledger and the item ledger share the table but not their ids:
	// replaying the original hand settlement is still accepted and does not
	// change the total after the item deduction.
	CWriteOutcome HandAgain;
	ASSERT_TRUE(WriteHand(Db, MakeSettlement("hand-1", "alice", 100, nullptr, 0), &HandAgain)) << Db.Error();
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 90);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 2);
}

TEST(DouDizhuPoints, BackupOnlyItemWriteIsNotCommitted)
{
	constexpr int TEST_ITEM_PRICE_LARGE = 25;
	CPointsDb Db;
	ASSERT_TRUE(CPoints::EnsureTables(Db.Conn(), Db.Error(), Db.ErrorSize())) << Db.Error();
	CPointsSettlement Item;
	str_copy(Item.m_aHandId, "item-backup");
	Item.m_Count = 1;
	str_copy(Item.m_aEntries[0].m_aName, "alice");
	Item.m_aEntries[0].m_Delta = -TEST_ITEM_PRICE_LARGE;
	CItemPurchaseMetadata Meta;
	Meta.m_Item = true;
	Meta.m_ClientId = 0;
	Meta.m_ItemKind = static_cast<int>(EItemKind::TOMATO);
	Meta.m_Price = TEST_ITEM_PRICE_LARGE;
	str_copy(Meta.m_aKey, "item-backup");
	bool Committed = false;
	int64_t Points = 0;
	CWriteOutcome Backup;
	ASSERT_TRUE(WriteHand(Db, Item, &Backup, Write::BACKUP_FIRST, &Meta, &Committed, &Points)) << Db.Error();
	EXPECT_FALSE(Committed);
	EXPECT_EQ(Points, 0);
	bool Found = false;
	EXPECT_EQ(Db.ReadPoints("alice", &Found), 0);
	EXPECT_EQ(Db.CountRows("ddz_hands"), 0);
	EXPECT_EQ(Db.CountRows("ddz_hands_backup"), 1);
}
