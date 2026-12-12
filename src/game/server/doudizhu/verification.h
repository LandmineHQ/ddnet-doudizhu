#ifndef GAME_SERVER_DOUDIZHU_VERIFICATION_H
#define GAME_SERVER_DOUDIZHU_VERIFICATION_H

#include "cards.h"

#include <game/prng.h>

#include <engine/shared/protocol.h>

#include <cstdint>

namespace doudizhu
{
// The room between the resource list and the lobby. A client has to read a card
// code off the table and click the same cards in the same order before it is
// allowed into the lobby.
//
// Eight candidates are laid out at once and four of them, in a shuffled order,
// are the code. Both the candidate row and the code are free of duplicates: a
// card is selected by clicking it and deselected by clicking it again, so a code
// that named the same card twice could never be entered by that interaction.
constexpr int VERIFICATION_CANDIDATE_COUNT = 8;
constexpr int VERIFICATION_CODE_LENGTH = 4;

// One client's challenge. It is a plain value so the projection can be a pure
// function of it and a unit test can build one by hand.
struct CVerificationChallenge
{
	bool m_Active = false;
	CCard m_aCandidates[VERIFICATION_CANDIDATE_COUNT] = {};
	CCard m_aCode[VERIFICATION_CODE_LENGTH] = {};
	// Candidate indices in the order the viewer clicked them. The answer is
	// compared against this sequence, not against a set.
	int m_aSelection[VERIFICATION_CODE_LENGTH] = {};
	int m_SelectionCount = 0;
	// True when the previous attempt failed. The next attempt starts from a new
	// challenge and keeps this flag so the room can say why the cards changed.
	bool m_Failed = false;
	// Increments with every generated challenge, so the room and the tests can
	// tell a refresh from the challenge they had before.
	int m_Round = 0;
};

// Per connection verification state. The random stream is a private instance per
// client: it never reads or advances the deal stream of CTableSession, so a
// client that retries the code cannot influence which cards are dealt.
class CVerificationRoom
{
public:
	enum class ESubmitResult : unsigned char
	{
		// No challenge, or an index outside the table.
		REJECTED = 0,
		// The selection does not match. The whole challenge was replaced.
		WRONG,
		// The selection matches and the client may enter the lobby.
		CORRECT,
	};

	bool InRoom(int ClientId) const;
	bool HasChallenge(int ClientId) const;
	const CVerificationChallenge &Challenge(int ClientId) const;
	// Empty challenge for an unusable client id. Returned by reference so the
	// projection can read it without a null branch.
	static const CVerificationChallenge &EmptyChallenge();

	// Seeds the private stream and generates the first challenge. Returns false
	// only for a client id outside the table or a shuffle that could not run.
	bool Begin(int ClientId, const uint64_t aSeed[2]);
	// Click on one candidate. A click on an unselected candidate appends it; a
	// click on a selected one removes it and keeps the order of the others. A
	// full selection ignores further clicks, so the code can never be longer
	// than the length it compares.
	bool Toggle(int ClientId, int CandidateIndex);
	void ClearSelection(int ClientId);
	// Compares the selection against the code. A mismatch, including a
	// selection that is too short, replaces the candidates and the code, clears
	// the selection and records the failure, so a stale answer can never be
	// retried against the cards a client has already seen.
	ESubmitResult Submit(int ClientId);
	bool IsSelected(int ClientId, int CandidateIndex) const;

	void Clear(int ClientId);
	void ClearAll();

private:
	CVerificationChallenge m_aChallenges[MAX_CLIENTS];
	// Per client stream. Seeded once per Begin, then advanced by every refresh,
	// so a retry gets a different challenge without another seed.
	CPrng m_aPrng[MAX_CLIENTS];

	bool InRange(int ClientId) const;
	bool Generate(int ClientId);
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_VERIFICATION_H
