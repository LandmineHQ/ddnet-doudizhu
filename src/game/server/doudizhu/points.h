#ifndef GAME_SERVER_DOUDIZHU_POINTS_H
#define GAME_SERVER_DOUDIZHU_POINTS_H

#include "session.h"

#include <engine/server/databases/connection_pool.h>
#include <engine/shared/protocol.h>

#include <cstdint>
#include <memory>

class IDbConnection;

namespace doudizhu
{
// The client scoreboard is an integer field with a fixed range. A long lived
// total may leave it, so the display value is clamped while the stored value and
// `/points` keep the exact number.
constexpr int POINTS_DISPLAY_MIN = -999;
constexpr int POINTS_DISPLAY_MAX = 99999;

enum class EPointsQueryKind
{
	POINTS,
	RANK,
};

// Parses `/points [player_name]` and `/rank [player_name]` chat command text
// (without the leading `/`). Returns false for unrelated commands so stock
// commands such as `/pointsfoo` or `/rankteam` fall through untouched.
// An empty `pTargetName` means the caller's own bound name. When the trimmed
// target does not fit in `TargetNameSize`, the function still returns true,
// clears `pTargetName`, and sets `*pTooLong = true` instead of truncating to a
// prefix name.
bool ParsePointsChatCommand(const char *pText, EPointsQueryKind *pKind, char *pTargetName, int TargetNameSize,
	bool *pTooLong = nullptr);

int ClampPointsForDisplay(int64_t Points);

// One seat's share of a settled hand. The name is the exact player name the
// seat belonged to when the hand was dealt, never the name of the AI that may
// have finished the seat.
struct CPointsSettlementEntry
{
	char m_aName[MAX_NAME_LENGTH] = "";
	int m_Delta = 0;
};

// A settled hand. `(HandId, Name)` is the idempotency key of the database, so
// the same hand may be submitted again after a failure without adding a delta
// twice.
struct CPointsSettlement
{
	char m_aHandId[65] = "";
	int m_Count = 0;
	CPointsSettlementEntry m_aEntries[MAX_SEATS] = {};
};

// Outcome of one asynchronous read. The worker writes it, the server thread
// reads only after `m_Completed` is set.
struct CPointsLoadResult : ISqlResult
{
	int m_ClientId = -1;
	int m_Generation = 0;
	// Incremented for every load of one binding. A settlement that lands while a
	// read is in flight advances it, so the older read cannot roll the newly
	// credited total back to its pre settlement value.
	int m_Serial = 0;
	char m_aName[MAX_NAME_LENGTH] = "";
	bool m_Found = false;
	int64_t m_Points = 0;
	char m_aError[128] = "";
};

struct CPointsQueryResult : ISqlResult
{
	int m_ClientId = -1;
	int m_Generation = 0;
	EPointsQueryKind m_Kind = EPointsQueryKind::POINTS;
	char m_aName[MAX_NAME_LENGTH] = "";
	bool m_Found = false;
	int64_t m_Points = 0;
	int m_Rank = 0;
	char m_aError[128] = "";
};

void FormatPointsQueryMessage(const CPointsQueryResult &Result, char *pEnglish, int EnglishSize,
	char *pChinese, int ChineseSize);

// Item purchase metadata carried by the same idempotent ledger write path as a
// settled hand. `m_aKey` is the ledger idempotency key of the purchase; the
// ledger delta is `-m_Price`. An item purchase allows the total to go negative.
struct CItemPurchaseMetadata
{
	bool m_Item = false;
	int m_ClientId = -1;
	int m_Generation = 0;
	int m_ItemKind = 0;
	int m_Price = 0;
	int m_TargetSeat = -1;
	int m_TargetClient = -1;
	char m_aTargetName[MAX_NAME_LENGTH] = "";
	char m_aBuyerName[MAX_NAME_LENGTH] = "";
	char m_aKey[65] = "";
};

// Copyable outcome handed to the controller after the database worker has
// committed a purchase (or definitively abandoned it). ISqlResult is not
// copyable, so the queue uses this plain struct.
struct CItemPurchaseResult
{
	bool m_Committed = false;
	bool m_Failed = false;
	int m_ClientId = -1;
	int m_Generation = 0;
	int m_ItemKind = 0;
	int m_Price = 0;
	int m_TargetSeat = -1;
	int m_TargetClient = -1;
	char m_aTargetName[MAX_NAME_LENGTH] = "";
	char m_aBuyerName[MAX_NAME_LENGTH] = "";
	char m_aKey[65] = "";
	int64_t m_Points = 0;
	char m_aError[128] = "";
};

// Outcome of one settlement write. `m_Success` of the base result already says
// whether the normal database committed; the error text is for the log.
struct CPointsWriteResult : ISqlResult
{
	char m_aHandId[65] = "";
	char m_aError[128] = "";
	// Set only by the normal write. `ISqlResult::m_Success` is true even when
	// only the backup step succeeded, so the server thread cannot use it to
	// decide whether the total was credited.
	bool m_NormalCommitted = false;
	// Authoritative total per entry after the transaction, read back from the
	// database. The cache takes these values instead of applying the delta a
	// second time, so a replayed hand cannot double a displayed total.
	int64_t m_aPoints[MAX_SEATS] = {};
	bool m_aValid[MAX_SEATS] = {};
	// Item metadata copied from the request so the worker result still says
	// which purchase it belongs to. `m_ItemCommitted` is set only by the normal
	// transaction, never by a backup or cleanup phase.
	CItemPurchaseMetadata m_Item;
	bool m_ItemCommitted = false;
	int64_t m_ItemPoints = 0;
};

struct CPointsLoadRequest : ISqlData
{
	explicit CPointsLoadRequest(std::shared_ptr<CPointsLoadResult> pResult) :
		ISqlData(std::move(pResult)) {}
	int m_ClientId = -1;
	int m_Generation = 0;
	int m_Serial = 0;
	char m_aName[MAX_NAME_LENGTH] = "";
};

struct CPointsQueryRequest : ISqlData
{
	explicit CPointsQueryRequest(std::shared_ptr<CPointsQueryResult> pResult) :
		ISqlData(std::move(pResult)) {}
	int m_ClientId = -1;
	int m_Generation = 0;
	EPointsQueryKind m_Kind = EPointsQueryKind::POINTS;
	char m_aName[MAX_NAME_LENGTH] = "";
};

struct CPointsWriteRequest : ISqlData
{
	explicit CPointsWriteRequest(std::shared_ptr<CPointsWriteResult> pResult) :
		ISqlData(std::move(pResult)) {}
	CPointsSettlement m_Settlement;
	CItemPurchaseMetadata m_Item;
};

// Server side bean points of the Dou Dizhu game type, stored in its own tables
// (`%s_ddz_points`, `%s_ddz_hands`, `%s_ddz_hands_backup`). The class owns the
// per client cache, the asynchronous reads and the retrying settlement writes;
// it never touches the race points of `%s_points`.
//
// A player is identified by the exact name bytes the server reported. That is
// inheritance, not authentication: two people using one name share the beans.
class CPoints
{
public:
	explicit CPoints(CDbConnectionPool *pPool);
	~CPoints();

	CPoints(const CPoints &) = delete;
	CPoints &operator=(const CPoints &) = delete;

	// Called once per server tick. Consumes finished read results, schedules
	// retries and advances the write queue. `NowTick` is a server tick.
	void Tick(int NowTick);

	// Binds one connection to a name and starts an asynchronous load. A reload
	// of the same name only advances the generation if one is already pending.
	void Load(int ClientId, const char *pName, int NowTick);
	void Disconnect(int ClientId);
	// Clears every cache entry and forgets pending retries. Used on a map reset,
	// which does not change the database and therefore keeps stored points.
	void Reset();

	// Exact cached points, or 0 while the first load is still pending. A pending
	// value is never taken from another name or another occupant of the id.
	int64_t Score(int ClientId) const;
	// True once the bound name's score has been read from the database. A
	// purchase may only be submitted from a loaded cache entry.
	bool IsLoaded(int ClientId) const;
	// Name the cache entry belongs to, or "" while unbound.
	const char *BoundName(int ClientId) const;
	// Finds a loaded cache entry by exact name. Used by a handed off seat, whose
	// owner may still be connected under another client id.
	bool ScoreForName(const char *pName, int64_t *pPoints) const;

	// Starts a `/points` or `/rank` query. When `pTargetName` is null or empty,
	// the caller's own bound name is queried. Rate limited per client; returns
	// false when the query was suppressed or no request could be created. The
	// answer is delivered through TakeMessage.
	bool Query(int ClientId, int NowTick, EPointsQueryKind Kind = EPointsQueryKind::POINTS, const char *pTargetName = nullptr);
	bool TakeMessage(int *pClientId, char *pEnglish, int EnglishSize, char *pChinese, int ChineseSize, bool *pBroadcast = nullptr);
	bool QueryPending(int ClientId) const;

	// Queues one settled hand. Writing happens on the database thread. A
	// duplicate hand id that is still queued is ignored.
	bool SubmitSettlement(const CPointsSettlement &Settlement, int NowTick);
	// Queues one item purchase through the same idempotent ledger as a hand.
	// `pKey` is unique per connection and purchase; `Price` is positive and is
	// stored as a negative delta. No balance floor is applied: the total may go
	// negative. Returns false when the client is not loaded, the input is
	// invalid, the key is already queued, or the queue is full.
	bool SubmitItemPurchase(int ClientId, int Generation, const char *pKey, int ItemKind, int Price,
		int TargetSeat, int TargetClient, const char *pTargetName, int NowTick);
	// Pops the oldest committed or definitively failed item purchase result.
	bool TakeItemResult(CItemPurchaseResult *pOut);
	// Number of settlements that are queued or waiting for a result, for logs.
	int PendingSettlements() const;

	// Database worker entry points. Public so the tests can call them against a
	// connection of their own; the controller only uses the class itself.
	static bool EnsureTables(IDbConnection *pConnection, char *pError, int ErrorSize);
	static bool LoadPlayer(IDbConnection *pConnection, const ISqlData *pData, char *pError, int ErrorSize);
	static bool QueryPlayer(IDbConnection *pConnection, const ISqlData *pData, char *pError, int ErrorSize);
	static bool WriteSettlement(IDbConnection *pConnection, const ISqlData *pData, Write W, char *pError, int ErrorSize);

private:
	static constexpr int MAX_PENDING_WRITES = 16;
	static constexpr int MAX_ITEM_RESULTS = 32;
	static constexpr int MAX_MESSAGES = 8;
	static constexpr int MAX_WRITE_ATTEMPTS = 3;
	static constexpr int WRITE_RETRY_TICKS = 5 * 50;
	static constexpr int MAX_LOAD_ATTEMPTS = 3;
	static constexpr int LOAD_RETRY_TICKS = 5 * 50;

	struct CClientState
	{
		bool m_Bound = false;
		char m_aName[MAX_NAME_LENGTH] = "";
		int m_Generation = 0;
		bool m_Loaded = false;
		int64_t m_Points = 0;
		int m_LoadSerial = 0;
		int m_LastQueryTick = -100000;
		EPointsQueryKind m_QueryKind = EPointsQueryKind::POINTS;
		char m_aQueryName[MAX_NAME_LENGTH] = "";
		std::shared_ptr<CPointsLoadResult> m_pLoad;
		std::shared_ptr<CPointsQueryResult> m_pQuery;
		int m_LoadAttempts = 0;
		int m_LoadRetryTick = -1;
	};

	struct CPendingWrite
	{
		bool m_Active = false;
		CPointsSettlement m_Settlement;
		int m_Attempts = 0;
		int m_NextAttemptTick = 0;
		bool m_RetryScheduled = false;
		CItemPurchaseMetadata m_Item;
		std::shared_ptr<CPointsWriteResult> m_pResult;
	};
	struct CMessage
	{
		int m_ClientId = -1;
		bool m_Broadcast = false;
		char m_aEnglish[256] = "";
		char m_aChinese[256] = "";
	};

	int m_QueryRateTicks = 50;
	CDbConnectionPool *m_pPool = nullptr;
	CClientState m_aClients[MAX_CLIENTS];
	CPendingWrite m_aWrites[MAX_PENDING_WRITES];
	CMessage m_aMessages[MAX_MESSAGES];
	int m_MessageCount = 0;
	CItemPurchaseResult m_aItemResults[MAX_ITEM_RESULTS];
	int m_ItemResultCount = 0;

	void StartLoad(int ClientId, int NowTick);
	void StartQuery(int ClientId, int NowTick);
	void ProcessLoads(int NowTick);
	void ProcessQueries();
	void ProcessWrites(int NowTick);
	bool QueueWrite(const CPointsSettlement &Settlement, const CItemPurchaseMetadata &Item, int NowTick);
	void StartWrite(CPendingWrite &Pending, const char *pDebugName);
	void PushItemResult(const CItemPurchaseResult &Result);
	void QueueMessage(int ClientId, const char *pEnglish, const char *pChinese, bool Broadcast = false);
	void ApplySettlementToCache(const CPointsSettlement &Settlement, const CPointsWriteResult &Result);
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_POINTS_H
