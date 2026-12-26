#include "points.h"

#include <base/log.h>
#include <base/str.h>

#include <engine/server/databases/connection.h>

#include <algorithm>
#include <cinttypes>

namespace doudizhu
{
namespace
{
bool IsAsciiSpace(char C)
{
	return C == ' ' || C == '\t' || C == '\r' || C == '\n';
}

const char *MatchCommandPrefix(const char *pText, const char *pCommand)
{
	const int Len = str_length(pCommand);
	if(str_comp_nocase_num(pText, pCommand, Len) != 0)
		return nullptr;
	if(pText[Len] == '\0' || IsAsciiSpace(pText[Len]))
		return pText + Len;
	return nullptr;
}

int64_t SaturatingAddPoints(int64_t A, int64_t B)
{
	if(B > 0 && A > INT64_MAX - B)
		return INT64_MAX;
	if(B < 0 && A < INT64_MIN - B)
		return INT64_MIN;
	return A + B;
}

bool Prepare(IDbConnection *pConnection, const char *pStmt, char *pError, int ErrorSize)
{
	return pConnection->PrepareStatement(pStmt, pError, ErrorSize);
}

bool ExecutePrepared(IDbConnection *pConnection, char *pError, int ErrorSize)
{
	int Updated = 0;
	return pConnection->ExecuteUpdate(&Updated, pError, ErrorSize);
}

// Runs a statement that has no bind parameters. Data definition statements are
// executed the same way as any other prepared statement, so the table setup does
// not need a second entry point of the connection interface.
bool ExecuteStatement(IDbConnection *pConnection, const char *pStmt, char *pError, int ErrorSize)
{
	if(!Prepare(pConnection, pStmt, pError, ErrorSize))
		return false;
	return ExecutePrepared(pConnection, pError, ErrorSize);
}

// Reads the ledger delta of one key. Returns false on SQL failure only; pFound
// tells whether the row exists.
bool ReadLedgerDelta(IDbConnection *pConnection, const char *pTable, const char *pHandId, const char *pName,
	bool *pFound, int *pDelta, char *pError, int ErrorSize)
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "SELECT Delta FROM %s WHERE HandId=? AND Name=?", pTable);
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindString(1, pHandId);
	pConnection->BindString(2, pName);
	bool End = true;
	if(!pConnection->Step(&End, pError, ErrorSize))
		return false;
	*pFound = !End;
	if(*pFound)
		*pDelta = pConnection->GetInt(1);
	return true;
}

// Inserts one immutable ledger row. `pInserted` reports whether this call
// created the row: that is the only condition under which the total may receive
// the delta. A replay with a different delta is a conflict and must never
// change the total, so it fails instead of being ignored.
bool InsertLedgerEntry(IDbConnection *pConnection, const char *pTable, const char *pHandId, const char *pName,
	int Delta, bool *pInserted, char *pError, int ErrorSize)
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "%s INTO %s(HandId, Name, Delta) VALUES (?, ?, ?)",
		pConnection->InsertIgnore(), pTable);
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindString(1, pHandId);
	pConnection->BindString(2, pName);
	pConnection->BindInt(3, Delta);
	int Updated = 0;
	if(!pConnection->ExecuteUpdate(&Updated, pError, ErrorSize))
		return false;
	*pInserted = Updated > 0;
	if(*pInserted)
		return true;

	bool Found = false;
	int Existing = 0;
	if(!ReadLedgerDelta(pConnection, pTable, pHandId, pName, &Found, &Existing, pError, ErrorSize))
		return false;
	if(!Found)
	{
		str_copy(pError, "ledger row vanished after insert", ErrorSize);
		return false;
	}
	if(Existing != Delta)
	{
		str_format(pError, ErrorSize, "hand %s already settled for %s with a different delta", pHandId, pName);
		return false;
	}
	return true;
}

bool InsertPointsRowIfMissing(IDbConnection *pConnection, const char *pName, char *pError, int ErrorSize)
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "%s INTO %s_ddz_points(Name, Points) VALUES (?, 0)",
		pConnection->InsertIgnore(), pConnection->GetPrefix());
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindString(1, pName);
	return ExecutePrepared(pConnection, pError, ErrorSize);
}

bool ReadPoints(IDbConnection *pConnection, const char *pName, bool *pFound, int64_t *pPoints,
	char *pError, int ErrorSize)
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "SELECT Points FROM %s_ddz_points WHERE Name=?", pConnection->GetPrefix());
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindString(1, pName);
	bool End = true;
	if(!pConnection->Step(&End, pError, ErrorSize))
		return false;
	*pFound = !End;
	if(*pFound)
		*pPoints = pConnection->GetInt64(1);
	return true;
}

bool WritePoints(IDbConnection *pConnection, const char *pName, int64_t Points, char *pError, int ErrorSize)
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "UPDATE %s_ddz_points SET Points=? WHERE Name=?", pConnection->GetPrefix());
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindInt64(1, Points);
	pConnection->BindString(2, pName);
	return ExecutePrepared(pConnection, pError, ErrorSize);
}

bool WriteSettlementImpl(IDbConnection *pConnection, const CPointsWriteRequest *pRequest,
	CPointsWriteResult *pResult, Write W, char *pError, int ErrorSize);
} // namespace

bool ParsePointsChatCommand(const char *pText, EPointsQueryKind *pKind, char *pTargetName, int TargetNameSize,
	bool *pTooLong)
{
	if(pTooLong != nullptr)
		*pTooLong = false;
	if(pTargetName != nullptr && TargetNameSize > 0)
		pTargetName[0] = '\0';
	if(pText == nullptr)
		return false;

	EPointsQueryKind Kind = EPointsQueryKind::POINTS;
	const char *pRest = MatchCommandPrefix(pText, "points");
	if(pRest == nullptr)
	{
		pRest = MatchCommandPrefix(pText, "rank");
		if(pRest == nullptr)
			return false;
		Kind = EPointsQueryKind::RANK;
	}

	if(pKind != nullptr)
		*pKind = Kind;

	while(IsAsciiSpace(*pRest))
		pRest++;
	int Len = str_length(pRest);
	while(Len > 0 && IsAsciiSpace(pRest[Len - 1]))
		Len--;

	if(Len == 0 || pTargetName == nullptr || TargetNameSize <= 0)
		return true;
	if(Len >= TargetNameSize)
	{
		if(pTooLong != nullptr)
			*pTooLong = true;
		return true;
	}
	str_copy(pTargetName, pRest, Len + 1);
	return true;
}

void FormatPointsQueryMessage(const CPointsQueryResult &Result, char *pEnglish, int EnglishSize,
	char *pChinese, int ChineseSize)
{
	if(!Result.m_Success)
	{
		const char *pCmd = Result.m_Kind == EPointsQueryKind::RANK ? "/rank" : "/points";
		if(pEnglish != nullptr)
			str_format(pEnglish, EnglishSize, "%s is temporarily unavailable, try again in a moment.", pCmd);
		if(pChinese != nullptr)
			str_format(pChinese, ChineseSize, "%s 暂时不可用，请稍后再试。", pCmd);
		return;
	}
	if(!Result.m_Found)
	{
		if(Result.m_Kind == EPointsQueryKind::RANK)
		{
			if(pEnglish != nullptr)
				str_format(pEnglish, EnglishSize, "%s has no Dou Dizhu rank yet.", Result.m_aName);
			if(pChinese != nullptr)
				str_format(pChinese, ChineseSize, "%s 还没有斗地主排名。", Result.m_aName);
		}
		else
		{
			if(pEnglish != nullptr)
				str_format(pEnglish, EnglishSize, "%s has no Dou Dizhu beans yet.", Result.m_aName);
			if(pChinese != nullptr)
				str_format(pChinese, ChineseSize, "%s 还没有欢乐豆记录。", Result.m_aName);
		}
		return;
	}
	if(Result.m_Kind == EPointsQueryKind::RANK)
	{
		if(pEnglish != nullptr)
			str_format(pEnglish, EnglishSize, "%s: rank #%d", Result.m_aName, Result.m_Rank);
		if(pChinese != nullptr)
			str_format(pChinese, ChineseSize, "%s：欢乐豆排名第 %d", Result.m_aName, Result.m_Rank);
	}
	else
	{
		if(pEnglish != nullptr)
			str_format(pEnglish, EnglishSize, "%s: %" PRId64 " beans", Result.m_aName, Result.m_Points);
		if(pChinese != nullptr)
			str_format(pChinese, ChineseSize, "%s：%" PRId64 " 欢乐豆", Result.m_aName, Result.m_Points);
	}
}

int ClampPointsForDisplay(int64_t Points)
{
	if(Points < POINTS_DISPLAY_MIN)
		return POINTS_DISPLAY_MIN;
	if(Points > POINTS_DISPLAY_MAX)
		return POINTS_DISPLAY_MAX;
	return static_cast<int>(Points);
}

bool CPoints::EnsureTables(IDbConnection *pConnection, char *pError, int ErrorSize)
{
	char aBuf[1024];
	pConnection->FormatCreateDouDizhuPoints(aBuf, sizeof(aBuf));
	if(!ExecuteStatement(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->FormatCreateDouDizhuHands(aBuf, sizeof(aBuf), /* Backup */ false);
	if(!ExecuteStatement(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->FormatCreateDouDizhuHands(aBuf, sizeof(aBuf), /* Backup */ true);
	return ExecuteStatement(pConnection, aBuf, pError, ErrorSize);
}

bool CPoints::LoadPlayer(IDbConnection *pConnection, const ISqlData *pData, char *pError, int ErrorSize)
{
	const auto *pRequest = dynamic_cast<const CPointsLoadRequest *>(pData);
	auto *pResult = dynamic_cast<CPointsLoadResult *>(pData->m_pResult.get());
	if(pRequest == nullptr || pResult == nullptr)
	{
		str_copy(pError, "invalid load request", ErrorSize);
		return false;
	}
	// The fallback also upgrades a database that was set up before these tables
	// existed, so the worker never depends on the setup having run.
	if(!EnsureTables(pConnection, pError, ErrorSize))
		return false;
	bool Found = false;
	int64_t Points = 0;
	if(!ReadPoints(pConnection, pRequest->m_aName, &Found, &Points, pError, ErrorSize))
		return false;
	pResult->m_ClientId = pRequest->m_ClientId;
	pResult->m_Generation = pRequest->m_Generation;
	pResult->m_Serial = pRequest->m_Serial;
	str_copy(pResult->m_aName, pRequest->m_aName, sizeof(pResult->m_aName));
	pResult->m_Found = Found;
	pResult->m_Points = Found ? Points : 0;
	return true;
}

bool CPoints::QueryPlayer(IDbConnection *pConnection, const ISqlData *pData, char *pError, int ErrorSize)
{
	const auto *pRequest = dynamic_cast<const CPointsQueryRequest *>(pData);
	auto *pResult = dynamic_cast<CPointsQueryResult *>(pData->m_pResult.get());
	if(pRequest == nullptr || pResult == nullptr)
	{
		str_copy(pError, "invalid query request", ErrorSize);
		return false;
	}
	if(!EnsureTables(pConnection, pError, ErrorSize))
		return false;

	pResult->m_ClientId = pRequest->m_ClientId;
	pResult->m_Generation = pRequest->m_Generation;
	pResult->m_Kind = pRequest->m_Kind;
	str_copy(pResult->m_aName, pRequest->m_aName, sizeof(pResult->m_aName));

	bool Found = false;
	int64_t Points = 0;
	if(!ReadPoints(pConnection, pRequest->m_aName, &Found, &Points, pError, ErrorSize))
		return false;
	if(!Found)
	{
		pResult->m_Found = false;
		return true;
	}

	if(pRequest->m_Kind != EPointsQueryKind::RANK)
	{
		pResult->m_Found = true;
		pResult->m_Points = Points;
		pResult->m_Rank = 0;
		return true;
	}

	// Ties share a rank: the rank counts the players strictly ahead, so it does
	// not depend on the order rows happen to be returned in.
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "SELECT COUNT(*) FROM %s_ddz_points WHERE Points > ?", pConnection->GetPrefix());
	if(!Prepare(pConnection, aBuf, pError, ErrorSize))
		return false;
	pConnection->BindInt64(1, Points);
	bool End = true;
	if(!pConnection->Step(&End, pError, ErrorSize))
		return false;
	const int Ahead = End ? 0 : pConnection->GetInt(1);

	pResult->m_Found = true;
	pResult->m_Points = Points;
	pResult->m_Rank = Ahead + 1;
	return true;
}

bool CPoints::WriteSettlement(IDbConnection *pConnection, const ISqlData *pData, Write W, char *pError, int ErrorSize)
{
	const auto *pRequest = dynamic_cast<const CPointsWriteRequest *>(pData);
	auto *pResult = dynamic_cast<CPointsWriteResult *>(pData->m_pResult.get());
	if(pRequest == nullptr || pResult == nullptr)
	{
		str_copy(pError, "invalid write request", ErrorSize);
		return false;
	}
	// The pool only sees the returned bool; the error text has to survive in the
	// result as well, because the server thread reads it to decide about a retry.
	const bool Success = WriteSettlementImpl(pConnection, pRequest, pResult, W, pError, ErrorSize);
	if(!Success)
		str_copy(pResult->m_aError, pError, sizeof(pResult->m_aError));
	return Success;
}

namespace
{
bool WriteSettlementImpl(IDbConnection *pConnection, const CPointsWriteRequest *pRequest,
	CPointsWriteResult *pResult, Write W, char *pError, int ErrorSize)
{
	const CPointsSettlement &Settlement = pRequest->m_Settlement;

	if(W == Write::NORMAL_SUCCEEDED)
	{
		// The normal database committed the hand, so the intent copy may go. A
		// missing backup row means the cleanup already ran; that is not an error
		// of this hand.
		char aBuf[512];
		str_format(aBuf, sizeof(aBuf), "DELETE FROM %s_ddz_hands_backup WHERE HandId=? AND Name=?",
			pConnection->GetPrefix());
		for(int Index = 0; Index < Settlement.m_Count; Index++)
		{
			const CPointsSettlementEntry &Entry = Settlement.m_aEntries[Index];
			if(Entry.m_aName[0] == '\0')
				continue;
			if(!Prepare(pConnection, aBuf, pError, ErrorSize))
				return false;
			pConnection->BindString(1, Settlement.m_aHandId);
			pConnection->BindString(2, Entry.m_aName);
			int Updated = 0;
			if(!pConnection->ExecuteUpdate(&Updated, pError, ErrorSize))
				return false;
		}
		return true;
	}
	if(W == Write::NORMAL_FAILED)
	{
		// The backup row is the only remaining intent of this hand. It is kept
		// untouched: moving it back and deleting it is exactly how a retried
		// hand could be credited twice.
		return true;
	}

	if(!CPoints::EnsureTables(pConnection, pError, ErrorSize))
		return false;

	if(W == Write::BACKUP_FIRST)
	{
		char aBackupTable[512];
		str_format(aBackupTable, sizeof(aBackupTable), "%s_ddz_hands_backup", pConnection->GetPrefix());
		for(int Index = 0; Index < Settlement.m_Count; Index++)
		{
			const CPointsSettlementEntry &Entry = Settlement.m_aEntries[Index];
			if(Entry.m_aName[0] == '\0')
				continue;
			bool Inserted = false;
			if(!InsertLedgerEntry(pConnection, aBackupTable, Settlement.m_aHandId, Entry.m_aName,
				   Entry.m_Delta, &Inserted, pError, ErrorSize))
				return false;
		}
		return true;
	}

	// Normal write: the ledger insert and the total update of the whole hand are
	// one transaction, so a partially applied hand can never exist.
	if(!pConnection->BeginTransaction(pError, ErrorSize))
		return false;
	char aLedger[512];
	str_format(aLedger, sizeof(aLedger), "%s_ddz_hands", pConnection->GetPrefix());
	for(int Index = 0; Index < Settlement.m_Count; Index++)
	{
		const CPointsSettlementEntry &Entry = Settlement.m_aEntries[Index];
		if(Entry.m_aName[0] == '\0')
			continue;
		bool Inserted = false;
		if(!InsertLedgerEntry(pConnection, aLedger, Settlement.m_aHandId, Entry.m_aName, Entry.m_Delta,
			   &Inserted, pError, ErrorSize))
		{
			pConnection->RollbackTransaction(pError, ErrorSize);
			return false;
		}
		bool Found = false;
		int64_t Current = 0;
		if(!InsertPointsRowIfMissing(pConnection, Entry.m_aName, pError, ErrorSize) ||
			!ReadPoints(pConnection, Entry.m_aName, &Found, &Current, pError, ErrorSize) || !Found)
		{
			pConnection->RollbackTransaction(pError, ErrorSize);
			return false;
		}
		// Only a newly inserted ledger row may add its delta. A replay of an
		// identical key leaves the total as it already is, which also makes a
		// retry after a lost commit response safe.
		const int64_t UpdatedPoints = Inserted ? SaturatingAddPoints(Current, Entry.m_Delta) : Current;
		if(Inserted && !WritePoints(pConnection, Entry.m_aName, UpdatedPoints, pError, ErrorSize))
		{
			pConnection->RollbackTransaction(pError, ErrorSize);
			return false;
		}
		// The read back value is what the cache must show, so the server thread
		// never adds a delta a second time.
		pResult->m_aPoints[Index] = UpdatedPoints;
		pResult->m_aValid[Index] = true;
	}
	if(!pConnection->CommitTransaction(pError, ErrorSize))
	{
		pConnection->RollbackTransaction(pError, ErrorSize);
		return false;
	}
	pResult->m_NormalCommitted = true;
	if(pRequest->m_Item.m_Item && pResult->m_aValid[0])
	{
		pResult->m_ItemCommitted = true;
		pResult->m_ItemPoints = pResult->m_aPoints[0];
	}
	return true;
}
} // namespace

CPoints::CPoints(CDbConnectionPool *pPool) :
	m_pPool(pPool)
{
	Reset();
}

CPoints::~CPoints() = default;

void CPoints::Reset()
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
		m_aClients[Client] = CClientState{};
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
		m_aWrites[Index] = CPendingWrite{};
	for(int Index = 0; Index < MAX_ITEM_RESULTS; Index++)
		m_aItemResults[Index] = CItemPurchaseResult{};
	m_ItemResultCount = 0;
	m_MessageCount = 0;
}

void CPoints::Disconnect(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;
	// A queued settlement copy is self contained, so dropping the cache entry
	// cannot lose a hand of this player that is already on the write path.
	m_aClients[ClientId] = CClientState{};
}

int64_t CPoints::Score(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return 0;
	const CClientState &State = m_aClients[ClientId];
	return State.m_Loaded ? State.m_Points : 0;
}

bool CPoints::IsLoaded(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	const CClientState &State = m_aClients[ClientId];
	return State.m_Bound && State.m_Loaded && State.m_aName[0] != '\0';
}

const char *CPoints::BoundName(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return "";
	return m_aClients[ClientId].m_aName;
}

bool CPoints::ScoreForName(const char *pName, int64_t *pPoints) const
{
	if(pName == nullptr || pPoints == nullptr)
		return false;
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		const CClientState &State = m_aClients[Client];
		if(!State.m_Bound || !State.m_Loaded)
			continue;
		if(str_comp(State.m_aName, pName) == 0)
		{
			*pPoints = State.m_Points;
			return true;
		}
	}
	return false;
}

void CPoints::Load(int ClientId, const char *pName, int NowTick)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || pName == nullptr || pName[0] == '\0')
		return;
	CClientState &State = m_aClients[ClientId];
	if(State.m_Bound && str_comp(State.m_aName, pName) == 0)
	{
		if(State.m_Loaded)
			return;
		if(State.m_pLoad != nullptr && !State.m_pLoad->m_Completed)
			return;
	}
	const int Generation = State.m_Generation + 1;
	State = CClientState{};
	State.m_Bound = true;
	State.m_Generation = Generation;
	State.m_LoadAttempts = 1;
	str_copy(State.m_aName, pName);
	State.m_LoadRetryTick = -1;
	StartLoad(ClientId, NowTick);
}

void CPoints::StartLoad(int ClientId, int NowTick)
{
	(void)NowTick;
	CClientState &State = m_aClients[ClientId];
	auto pResult = std::make_shared<CPointsLoadResult>();
	auto pRequest = std::make_unique<CPointsLoadRequest>(pResult);
	pRequest->m_ClientId = ClientId;
	pRequest->m_Generation = State.m_Generation;
	// The serial advances with every read of this binding. A settlement that
	// lands meanwhile moves it again, so a read that started earlier can never
	// overwrite the newly committed total.
	State.m_LoadSerial++;
	pRequest->m_Serial = State.m_LoadSerial;
	str_copy(pRequest->m_aName, State.m_aName);
	State.m_pLoad = pResult;
	if(m_pPool != nullptr)
		m_pPool->Execute(&CPoints::LoadPlayer, std::move(pRequest), "ddz load points");
}

void CPoints::ProcessLoads(int NowTick)
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CClientState &State = m_aClients[Client];
		if(!State.m_Bound)
			continue;
		if(State.m_pLoad == nullptr)
		{
			if(State.m_LoadRetryTick >= 0 && NowTick >= State.m_LoadRetryTick &&
				State.m_LoadAttempts < MAX_LOAD_ATTEMPTS)
			{
				State.m_LoadAttempts++;
				State.m_LoadRetryTick = -1;
				StartLoad(Client, NowTick);
			}
			continue;
		}
		if(!State.m_pLoad->m_Completed)
			continue;
		const CPointsLoadResult &Result = *State.m_pLoad;
		if(Result.m_ClientId != Client || Result.m_Generation != State.m_Generation ||
			Result.m_Serial != State.m_LoadSerial || str_comp(Result.m_aName, State.m_aName) != 0)
		{
			// An answer for an older binding of this client id. It must not
			// overwrite the points of the name that is bound now.
			State.m_pLoad = nullptr;
			continue;
		}
		if(!State.m_pLoad->m_Success)
		{
			log_warn("doudizhu", "points load failed; client_id=%d name=%s", Client, State.m_aName);
			State.m_pLoad = nullptr;
			if(State.m_LoadAttempts < MAX_LOAD_ATTEMPTS)
				State.m_LoadRetryTick = NowTick + LOAD_RETRY_TICKS;
			continue;
		}
		State.m_Loaded = true;
		State.m_Points = Result.m_Found ? Result.m_Points : 0;
		State.m_LoadRetryTick = -1;
		State.m_pLoad = nullptr;
	}
}

bool CPoints::Query(int ClientId, int NowTick, EPointsQueryKind Kind, const char *pTargetName)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	CClientState &State = m_aClients[ClientId];
	if(!State.m_Bound || State.m_aName[0] == '\0')
		return false;
	if(State.m_pQuery != nullptr && !State.m_pQuery->m_Completed)
		return false;
	if(NowTick - State.m_LastQueryTick < m_QueryRateTicks)
		return false;
	const char *pEffectiveTarget = (pTargetName != nullptr && pTargetName[0] != '\0') ? pTargetName : State.m_aName;
	if(str_length(pEffectiveTarget) >= static_cast<int>(sizeof(State.m_aQueryName)))
		return false;
	State.m_LastQueryTick = NowTick;
	State.m_QueryKind = Kind;
	str_copy(State.m_aQueryName, pEffectiveTarget, sizeof(State.m_aQueryName));
	StartQuery(ClientId, NowTick);
	return true;
}

bool CPoints::QueryPending(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;
	return m_aClients[ClientId].m_pQuery != nullptr && !m_aClients[ClientId].m_pQuery->m_Completed;
}

void CPoints::StartQuery(int ClientId, int NowTick)
{
	(void)NowTick;
	CClientState &State = m_aClients[ClientId];
	auto pResult = std::make_shared<CPointsQueryResult>();
	auto pRequest = std::make_unique<CPointsQueryRequest>(pResult);
	pRequest->m_ClientId = ClientId;
	pRequest->m_Generation = State.m_Generation;
	pRequest->m_Kind = State.m_QueryKind;
	str_copy(pRequest->m_aName, State.m_aQueryName);
	State.m_pQuery = pResult;
	if(m_pPool != nullptr)
		m_pPool->Execute(&CPoints::QueryPlayer, std::move(pRequest), "ddz query points");
}

void CPoints::ProcessQueries()
{
	for(int Client = 0; Client < MAX_CLIENTS; Client++)
	{
		CClientState &State = m_aClients[Client];
		if(State.m_pQuery == nullptr || !State.m_pQuery->m_Completed)
			continue;
		const CPointsQueryResult &Result = *State.m_pQuery;
		if(Result.m_ClientId != Client || Result.m_Generation != State.m_Generation ||
			Result.m_Kind != State.m_QueryKind || str_comp(Result.m_aName, State.m_aQueryName) != 0)
		{
			State.m_pQuery = nullptr;
			State.m_aQueryName[0] = '\0';
			continue;
		}
		char aEnglish[256];
		char aChinese[256];
		FormatPointsQueryMessage(Result, aEnglish, sizeof(aEnglish), aChinese, sizeof(aChinese));
		// Match stock DDNet: found /points and /rank results broadcast to all
		// players, while misses and errors reply only to the requester.
		QueueMessage(Client, aEnglish, aChinese, Result.m_Success && Result.m_Found);
		State.m_pQuery = nullptr;
		State.m_aQueryName[0] = '\0';
	}
}

void CPoints::QueueMessage(int ClientId, const char *pEnglish, const char *pChinese, bool Broadcast)
{
	if(m_MessageCount >= MAX_MESSAGES)
	{
		// Drop the oldest answer rather than overwrite a newer one. The cache is
		// unaffected either way: a suppressed answer is reported as unavailable,
		// never as a wrong score.
		for(int Index = 1; Index < m_MessageCount; Index++)
			m_aMessages[Index - 1] = m_aMessages[Index];
		m_MessageCount--;
	}
	CMessage &Message = m_aMessages[m_MessageCount++];
	Message.m_ClientId = ClientId;
	Message.m_Broadcast = Broadcast;
	str_copy(Message.m_aEnglish, pEnglish);
	str_copy(Message.m_aChinese, pChinese);
}

bool CPoints::TakeMessage(int *pClientId, char *pEnglish, int EnglishSize, char *pChinese, int ChineseSize, bool *pBroadcast)
{
	if(m_MessageCount <= 0)
		return false;
	const CMessage &Message = m_aMessages[0];
	if(pClientId != nullptr)
		*pClientId = Message.m_ClientId;
	if(pBroadcast != nullptr)
		*pBroadcast = Message.m_Broadcast;
	if(pEnglish != nullptr)
		str_copy(pEnglish, Message.m_aEnglish, EnglishSize);
	if(pChinese != nullptr)
		str_copy(pChinese, Message.m_aChinese, ChineseSize);
	for(int Index = 1; Index < m_MessageCount; Index++)
		m_aMessages[Index - 1] = m_aMessages[Index];
	m_MessageCount--;
	m_aMessages[m_MessageCount] = CMessage{};
	return true;
}

bool CPoints::SubmitSettlement(const CPointsSettlement &Settlement, int NowTick)
{
	if(Settlement.m_aHandId[0] == '\0' || Settlement.m_Count <= 0)
		return false;
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
	{
		const CPendingWrite &Pending = m_aWrites[Index];
		if(Pending.m_Active && str_comp(Pending.m_Settlement.m_aHandId, Settlement.m_aHandId) == 0)
			return true;
	}
	return QueueWrite(Settlement, CItemPurchaseMetadata{}, NowTick);
}

bool CPoints::SubmitItemPurchase(int ClientId, int Generation, const char *pKey, int ItemKind, int Price,
	int TargetSeat, int TargetClient, const char *pTargetName, int NowTick)
{
	if(!IsLoaded(ClientId) || pKey == nullptr || pKey[0] == '\0' || pTargetName == nullptr || pTargetName[0] == '\0' ||
		Price <= 0)
		return false;
	const char *pName = BoundName(ClientId);
	if(pName == nullptr || pName[0] == '\0')
		return false;
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
	{
		const CPendingWrite &Pending = m_aWrites[Index];
		if(Pending.m_Active && str_comp(Pending.m_Settlement.m_aHandId, pKey) == 0)
		{
			// A replayed key is not a new purchase. The caller keeps showing
			// the busy/pending state rather than firing a second deduction.
			log_warn("doudizhu", "item purchase key already queued; client_id=%d key=%s", ClientId, pKey);
			return false;
		}
	}
	CPointsSettlement Settlement;
	str_copy(Settlement.m_aHandId, pKey, sizeof(Settlement.m_aHandId));
	Settlement.m_Count = 1;
	str_copy(Settlement.m_aEntries[0].m_aName, pName, sizeof(Settlement.m_aEntries[0].m_aName));
	Settlement.m_aEntries[0].m_Delta = -Price;
	CItemPurchaseMetadata Item;
	Item.m_Item = true;
	Item.m_ClientId = ClientId;
	Item.m_Generation = Generation;
	Item.m_ItemKind = ItemKind;
	Item.m_Price = Price;
	Item.m_TargetSeat = TargetSeat;
	Item.m_TargetClient = TargetClient;
	str_copy(Item.m_aTargetName, pTargetName, sizeof(Item.m_aTargetName));
	str_copy(Item.m_aBuyerName, pName, sizeof(Item.m_aBuyerName));
	str_copy(Item.m_aKey, pKey, sizeof(Item.m_aKey));
	return QueueWrite(Settlement, Item, NowTick);
}

bool CPoints::QueueWrite(const CPointsSettlement &Settlement, const CItemPurchaseMetadata &Item, int NowTick)
{
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
	{
		CPendingWrite &Pending = m_aWrites[Index];
		if(Pending.m_Active)
			continue;
		Pending = CPendingWrite{};
		Pending.m_Active = true;
		Pending.m_Settlement = Settlement;
		Pending.m_Item = Item;
		Pending.m_Attempts = 1;
		Pending.m_NextAttemptTick = NowTick;
		StartWrite(Pending, Item.m_Item ? "ddz item purchase" : "ddz settle points");
		return true;
	}
	log_error("doudizhu", "points write queue full; key=%s", Settlement.m_aHandId);
	return false;
}

void CPoints::StartWrite(CPendingWrite &Pending, const char *pDebugName)
{
	Pending.m_pResult = std::make_shared<CPointsWriteResult>();
	str_copy(Pending.m_pResult->m_aHandId, Pending.m_Settlement.m_aHandId);
	Pending.m_pResult->m_Item = Pending.m_Item;
	auto pRequest = std::make_unique<CPointsWriteRequest>(Pending.m_pResult);
	pRequest->m_Settlement = Pending.m_Settlement;
	pRequest->m_Item = Pending.m_Item;
	if(m_pPool != nullptr)
		m_pPool->ExecuteWrite(&CPoints::WriteSettlement, std::move(pRequest), pDebugName);
}

void CPoints::PushItemResult(const CItemPurchaseResult &Result)
{
	if(m_ItemResultCount >= MAX_ITEM_RESULTS)
	{
		// Keep the newest purchases. The controller has at most one pending
		// purchase per client, so a full queue only happens when many clients
		// submit at once and none of the results have been consumed yet.
		for(int Index = 1; Index < m_ItemResultCount; Index++)
			m_aItemResults[Index - 1] = m_aItemResults[Index];
		m_ItemResultCount--;
	}
	m_aItemResults[m_ItemResultCount++] = Result;
	if(Result.m_Failed)
		log_warn("doudizhu", "item purchase failed; client_id=%d key=%s price=%d error=%s", Result.m_ClientId,
			Result.m_aKey, Result.m_Price, Result.m_aError[0] != '\0' ? Result.m_aError : "unknown");
	else
		log_info("doudizhu", "item purchase committed; client_id=%d key=%s kind=%d price=%d target=%s points=%lld",
			Result.m_ClientId, Result.m_aKey, Result.m_ItemKind, Result.m_Price, Result.m_aTargetName,
			static_cast<long long>(Result.m_Points));
}

bool CPoints::TakeItemResult(CItemPurchaseResult *pOut)
{
	if(pOut == nullptr || m_ItemResultCount <= 0)
		return false;
	*pOut = m_aItemResults[0];
	for(int Index = 1; Index < m_ItemResultCount; Index++)
		m_aItemResults[Index - 1] = m_aItemResults[Index];
	m_ItemResultCount--;
	m_aItemResults[m_ItemResultCount] = CItemPurchaseResult{};
	return true;
}

int CPoints::PendingSettlements() const
{
	int Count = 0;
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
		Count += m_aWrites[Index].m_Active ? 1 : 0;
	return Count;
}

void CPoints::ProcessWrites(int NowTick)
{
	for(int Index = 0; Index < MAX_PENDING_WRITES; Index++)
	{
		CPendingWrite &Pending = m_aWrites[Index];
		if(!Pending.m_Active)
			continue;
		if(Pending.m_pResult == nullptr)
		{
			// A failed attempt waits out its cooldown before the same hand id is
			// submitted again. Without this gate every tick would write again.
			if(!Pending.m_RetryScheduled || NowTick < Pending.m_NextAttemptTick)
				continue;
			Pending.m_RetryScheduled = false;
			StartWrite(Pending, Pending.m_Item.m_Item ? "ddz item purchase retry" : "ddz settle points retry");
			continue;
		}
		if(!Pending.m_pResult->m_Completed)
			continue;
		const CPointsWriteResult &Result = *Pending.m_pResult;
		if(Result.m_NormalCommitted)
		{
			ApplySettlementToCache(Pending.m_Settlement, Result);
			if(Pending.m_Item.m_Item)
			{
				CItemPurchaseResult Outcome;
				Outcome.m_Committed = Result.m_ItemCommitted;
				Outcome.m_ClientId = Pending.m_Item.m_ClientId;
				Outcome.m_Generation = Pending.m_Item.m_Generation;
				Outcome.m_ItemKind = Pending.m_Item.m_ItemKind;
				Outcome.m_Price = Pending.m_Item.m_Price;
				Outcome.m_TargetSeat = Pending.m_Item.m_TargetSeat;
				Outcome.m_TargetClient = Pending.m_Item.m_TargetClient;
				str_copy(Outcome.m_aTargetName, Pending.m_Item.m_aTargetName, sizeof(Outcome.m_aTargetName));
				str_copy(Outcome.m_aBuyerName, Pending.m_Item.m_aBuyerName, sizeof(Outcome.m_aBuyerName));
				str_copy(Outcome.m_aKey, Pending.m_Item.m_aKey, sizeof(Outcome.m_aKey));
				Outcome.m_Points = Result.m_ItemPoints;
				PushItemResult(Outcome);
			}
			Pending = CPendingWrite{};
			continue;
		}
		log_warn("doudizhu", "points settlement failed; hand=%s attempt=%d error=%s",
			Pending.m_Settlement.m_aHandId, Pending.m_Attempts,
			Result.m_aError[0] != '\0' ? Result.m_aError : "unknown");
		if(Pending.m_Attempts >= MAX_WRITE_ATTEMPTS)
		{
			// The immutable backup row is the only record left of this hand. It
			// is not moved back automatically: a second move could credit the
			// hand twice, and the operator has to inspect the ledger instead.
			log_error("doudizhu", "points settlement abandoned after %d attempts; hand=%s backup kept",
				Pending.m_Attempts, Pending.m_Settlement.m_aHandId);
			if(Pending.m_Item.m_Item)
			{
				CItemPurchaseResult Outcome;
				Outcome.m_Failed = true;
				Outcome.m_ClientId = Pending.m_Item.m_ClientId;
				Outcome.m_Generation = Pending.m_Item.m_Generation;
				Outcome.m_ItemKind = Pending.m_Item.m_ItemKind;
				Outcome.m_Price = Pending.m_Item.m_Price;
				Outcome.m_TargetSeat = Pending.m_Item.m_TargetSeat;
				Outcome.m_TargetClient = Pending.m_Item.m_TargetClient;
				str_copy(Outcome.m_aTargetName, Pending.m_Item.m_aTargetName, sizeof(Outcome.m_aTargetName));
				str_copy(Outcome.m_aBuyerName, Pending.m_Item.m_aBuyerName, sizeof(Outcome.m_aBuyerName));
				str_copy(Outcome.m_aKey, Pending.m_Item.m_aKey, sizeof(Outcome.m_aKey));
				str_copy(Outcome.m_aError, Result.m_aError[0] != '\0' ? Result.m_aError : "unknown",
					sizeof(Outcome.m_aError));
				PushItemResult(Outcome);
			}
			Pending = CPendingWrite{};
			continue;
		}
		Pending.m_Attempts++;
		Pending.m_NextAttemptTick = NowTick + WRITE_RETRY_TICKS;
		Pending.m_RetryScheduled = true;
		Pending.m_pResult = nullptr;
	}
}

void CPoints::ApplySettlementToCache(const CPointsSettlement &Settlement, const CPointsWriteResult &Result)
{
	for(int Index = 0; Index < Settlement.m_Count; Index++)
	{
		if(!Result.m_aValid[Index])
			continue;
		const CPointsSettlementEntry &Entry = Settlement.m_aEntries[Index];
		if(Entry.m_aName[0] == '\0')
			continue;
		for(int Client = 0; Client < MAX_CLIENTS; Client++)
		{
			CClientState &State = m_aClients[Client];
			if(!State.m_Bound || str_comp(State.m_aName, Entry.m_aName) != 0)
				continue;
			// The database value is authoritative. It already includes the delta
			// of a newly inserted ledger row, and an identical replay leaves it
			// unchanged, so the cache never adds a delta twice.
			State.m_Points = Result.m_aPoints[Index];
			State.m_Loaded = true;
			// A read that started before this commit would return the old total.
			// Its serial no longer matches, so its answer is discarded.
			State.m_LoadSerial++;
			State.m_pLoad = nullptr;
			State.m_LoadRetryTick = -1;
		}
	}
}

void CPoints::Tick(int NowTick)
{
	ProcessLoads(NowTick);
	ProcessQueries();
	ProcessWrites(NowTick);
}

} // namespace doudizhu
