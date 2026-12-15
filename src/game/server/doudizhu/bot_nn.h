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
	double Score() const { return m_Wp + 0.08 * std::tanh(m_Adp * 0.25); }
};

// Immutable neural weights loaded from `data/doudizhu_ai.bin` (INT8 per-row
// quantized factorized DDZ-Net). Pure C++17 with zero third-party runtime
// dependencies so the DDNet server builds everywhere unchanged.
class CBotNeuralModel
{
public:
	CBotNeuralModel();
	~CBotNeuralModel();

	int NumRoles() const;
	int StateDim(int Role) const;

	// Evaluate all legal actions for one observation.
	bool EvaluateObservation(const CBotObservation &Observation,
		const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
		std::vector<SNeuralActionEval> &Out, std::string *pError = nullptr) const;

	// Evaluate raw tensors for unit tests and parity verification.
	// pZ: 5*162 floats, pXState: StateDim(Role) floats,
	// pActionsExt: NumActions*124 floats, pOutQ: NumActions*2 floats ([wp, adp]).
	bool EvaluateRaw(int Role, const float *pZ, const float *pXState,
		const float *pActionsExt, int NumActions, float *pOutQ) const;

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
std::shared_ptr<const CBotNeuralModel> GetGlobalExpertModel();
bool HasGlobalExpertModel();

// Extract public 162*5 history tensor and state vector matching `sim_bridge.cpp`
// and `tools/doudizhu_ai/export_weights.py` bit-for-bit.
// pZ: 810 floats, pXState: 490 floats (379 used for landlord, 490 for farmers),
// pRoleOut: 0=landlord, 1=landlord_down, 2=landlord_up.
void ExtractNeuralState(const CBotObservation &Observation, float *pZ, float *pXState, int *pRoleOut);

// Build one 124-dim action feature vector for a candidate action.
void ExtractNeuralAction(const CBotObservation &Observation, const CPlay &Play, bool Pass, float *pActionOut);

uint32_t ComputeCrc32(const uint8_t *pData, size_t Size);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_BOT_NN_H
