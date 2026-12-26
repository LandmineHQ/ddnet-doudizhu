#ifndef GAME_SERVER_DOUDIZHU_BOT_NN_H
#define GAME_SERVER_DOUDIZHU_BOT_NN_H

#include "bot.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace doudizhu
{
struct SNeuralActionEval
{
	double m_Wp = 0.0;
	double m_Adp = 0.0;
	double m_WinProb = 0.5;
	double m_QWin = 1.0;
	double m_QLoss = -1.0;
	double m_Score = 0.0;
	double Score() const { return m_Score; }
};

enum class EPhaseHead : int
{
	BID = 0,
	ROB = 1,
	REVEAL = 2,
	DOUBLE = 3,
	COUNT = 4,
};

constexpr int BID_FEATURE_DIM = 120;
constexpr int ROB_FEATURE_DIM = 128;
constexpr int REVEAL_FEATURE_DIM = 176;
constexpr int DOUBLE_FEATURE_DIM = 292;
constexpr int PHASE_HIDDEN_DIM = 192;

// V3 (DDZNN02) unified public-information feature dimensions.
constexpr int V3_CARD_CHANNELS = 36;
constexpr int V3_NUM_RANKS = 15;
constexpr int V3_CARD_MATRIX_DIM = V3_CARD_CHANNELS * V3_NUM_RANKS; // 540
constexpr int V3_HIST_STEPS = 5;
constexpr int V3_HIST_STEP_DIM = 162;
constexpr int V3_HIST_DIM = V3_HIST_STEPS * V3_HIST_STEP_DIM; // 810
constexpr int V3_CTX_DIM = 160;
constexpr int V3_BELIEF_DIM = 108; // 2 * 54
constexpr int V3_ACTION_DIM = 156;
constexpr int V3_PHASE_HIDDEN_DIM = 384;

// Immutable neural weights loaded from `data/doudizhu_ai.bin` (INT8 per-row
// quantized factorized DDZ-Net v1 or v2 with bidding/robbing/reveal/doubling
// heads). Pure C++17 with zero third-party runtime dependencies so the DDNet
// server builds everywhere unchanged.
class CBotNeuralModel
{
public:
	CBotNeuralModel();
	~CBotNeuralModel();

	int FormatVersion() const;
	bool IsV3() const;
	int NumRoles() const;
	int StateDim(int Role) const;

	bool HasPhaseModels() const;
	int PhaseInDim(EPhaseHead Head) const;
	int PhaseOutDim(EPhaseHead Head) const;

	// Evaluate all legal actions for one observation.
	bool EvaluateObservation(const CBotObservation &Observation,
		const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
		std::vector<SNeuralActionEval> &Out, std::string *pError = nullptr) const;

	// Evaluate all legal actions AND optionally output the 108-float public-masked
	// opponent hand belief vector (54 floats for other1, 54 floats for other2).
	bool EvaluateObservationWithBelief(const CBotObservation &Observation,
		const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
		std::vector<SNeuralActionEval> &Out, float *pOutBelief108, std::string *pError = nullptr) const;

	// Fast public-only state value estimator returning (WinProb in [0,1], Ev) for
	// social reaction / mood tracking without peeking at any hidden hand.
	bool EvaluatePublicStateValue(const CBotObservation &Observation, double *pOutWinProb, double *pOutEv) const;

	// Evaluate raw tensors for unit tests and parity verification (v1/v2).
	// pZ: 5*162 floats, pXState: StateDim(Role) floats,
	// pActionsExt: NumActions*124 floats, pOutQ: NumActions*2 floats ([wp, adp]).
	bool EvaluateRaw(int Role, const float *pZ, const float *pXState,
		const float *pActionsExt, int NumActions, float *pOutQ) const;

	// Evaluate raw V3 tensors for unit tests and parity verification (v3/v4).
	// pCards: 36*15, pZ: 5*162, pCtx: 160, pBeliefMask/pBeliefKnown: 108,
	// pActionsV3: NumActions*156, pOutQ: NumActions*3 ([win_logit, q_win, q_loss]),
	// pOutBelief108: optional 108 floats (public-masked belief probabilities).
	bool EvaluateRawV3(int Role, const float *pCards, const float *pZ, const float *pCtx,
		const float *pBeliefMask, const float *pBeliefKnown,
		const float *pActionsV3, int NumActions, float *pOutQ, float *pOutBelief108 = nullptr) const;

	// Evaluate one raw phase feature vector into raw outputs (v2: [ev, wp_logit] * A;
	// v4: [win_logit, q_win, q_loss] * A).
	bool EvaluatePhaseRaw(EPhaseHead Head, const float *pFeatures, float *pOutValues) const;

	// High-level public-observation evaluators for non-play phases.
	// Outputs are normalized expected delta (delta / BaseScore) and win probability in (0, 1).
	bool EvaluateBid(const CBotObservation &Observation, float aOutEv[4], float aOutWp[4]) const;
	bool EvaluateRob(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const;
	bool EvaluateReveal(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const;
	bool EvaluateDouble(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const;

	struct SImpl;

private:
	friend std::shared_ptr<const CBotNeuralModel> LoadExpertModelFromMemory(const uint8_t *pData, size_t Size, std::string *pError);
	std::unique_ptr<SImpl> m_pImpl;
};

// Loads and validates the binary model with magic/version/bounds/CRC32 checks.
// Returns nullptr and fills pError on failure.
std::shared_ptr<const CBotNeuralModel> LoadExpertModelFromMemory(const uint8_t *pData, size_t Size, std::string *pError = nullptr);
std::shared_ptr<const CBotNeuralModel> LoadExpertModelFromFile(const char *pPath, std::string *pError = nullptr);

void SetGlobalExpertModel(std::shared_ptr<const CBotNeuralModel> pModel);
// Optional per-thread model override used by multi-threaded offline benchmarks
// comparing two neural binaries head-to-head; null clears the override.
void SetThreadLocalExpertModel(std::shared_ptr<const CBotNeuralModel> pModel);
std::shared_ptr<const CBotNeuralModel> GetGlobalExpertModel();
bool HasGlobalExpertModel();

// Extract public 162*5 history tensor and state vector matching `sim_bridge.cpp`
// and `tools/doudizhu_ai/export_weights.py` bit-for-bit.
// pZ: 810 floats, pXState: 490 floats (379 used for landlord, 490 for farmers),
// pRoleOut: 0=landlord, 1=landlord_down, 2=landlord_up.
void ExtractNeuralState(const CBotObservation &Observation, float *pZ, float *pXState, int *pRoleOut);

// Build one 124-dim action feature vector for a candidate action.
void ExtractNeuralAction(const CBotObservation &Observation, const CPlay &Play, bool Pass, float *pActionOut);

// V3 public-only feature extractors (single source of truth shared between
// offline C++ simulation, Phase 2 datagen, and server inference).
// pCards: 36*15 floats (channel-major [ch * 15 + rank]),
// pZ: 5*162 floats, pCtx: 160 floats,
// pBeliefMask / pBeliefKnown: 108 floats (exact public constraints on other1/other2),
// pRoleOut: 0=landlord, 1=landlord_down, 2=landlord_up.
void ExtractV3State(const CBotObservation &Observation, float *pCards, float *pZ, float *pCtx,
	float *pBeliefMask, float *pBeliefKnown, int *pRoleOut);

// Build one 156-dim V3 candidate action feature vector.
// pUnseenCounts: 15-int array of cards not in my hand and not played (for unbeatable-rank indicator);
// if null, computed internally from Observation.
void ExtractV3Action(const CBotObservation &Observation, const CPlay &Play, bool Pass,
	const int *pHandCounts, int HandEstPlays, const int *pUnseenCounts, float *pActionOut);

// Public-only feature extractors for BIDDING / ROBBING / REVEAL / DOUBLE.
// Single source of truth shared between offline data generation and server inference.
void ExtractBidFeatures(const CBotObservation &Observation, float *pOut);
void ExtractRobFeatures(const CBotObservation &Observation, float *pOut);
void ExtractRevealFeatures(const CBotObservation &Observation, float *pOut);
void ExtractDoubleFeatures(const CBotObservation &Observation, float *pOut);

uint32_t ComputeCrc32(const uint8_t *pData, size_t Size);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_BOT_NN_H
