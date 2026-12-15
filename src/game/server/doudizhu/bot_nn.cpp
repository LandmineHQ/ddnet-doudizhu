#include "bot_nn.h"

#include "cards.h"
#include "rules.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace doudizhu
{
namespace
{
constexpr int LSTM_IN = 162;
constexpr int LSTM_HID = 128;
constexpr int LSTM_GATES = LSTM_HID * 4;
constexpr int HIST_STEPS = 5;
constexpr int TRUNK_DIM = 384;
constexpr int ACT_DIM = 192;
constexpr int ACTION_EXT_DIM = 124;

struct SQuantLinear
{
	int m_OutDim = 0;
	int m_InDim = 0;
	std::vector<float> m_Weight;  // pre-dequantized [OutDim * InDim]
	std::vector<float> m_WeightT; // optional transposed [InDim * OutDim] for sparse inputs
	std::vector<float> m_Bias;
};

struct SQuantLstm
{
	std::vector<float> m_WeightIhT; // pre-dequantized transposed [LSTM_IN * LSTM_GATES]
	std::vector<float> m_WeightHh;  // pre-dequantized [LSTM_GATES * LSTM_HID]
	std::vector<float> m_Bias;      // m_BiasIh + m_BiasHh [LSTM_GATES]
};

struct SRoleModel
{
	int m_StateDim = 0;
	SQuantLstm m_Lstm;
	SQuantLinear m_s_in;
	SQuantLinear m_s_b1_fc1;
	SQuantLinear m_s_b1_fc2;
	SQuantLinear m_s_b2_fc1;
	SQuantLinear m_s_b2_fc2;
	SQuantLinear m_s_proj;
	SQuantLinear m_a_fc1;
	SQuantLinear m_a_fc2;
	SQuantLinear m_a_fc3;
	SQuantLinear m_a_out;
};

struct SPhaseModel
{
	int m_InDim = 0;
	int m_OutDim = 0;
	SQuantLinear m_fc1;
	SQuantLinear m_b1_fc1;
	SQuantLinear m_b1_fc2;
	SQuantLinear m_fc_out;
};

int ExpectedPhaseInDim(EPhaseHead Head)
{
	switch(Head)
	{
	case EPhaseHead::BID: return BID_FEATURE_DIM;
	case EPhaseHead::ROB: return ROB_FEATURE_DIM;
	case EPhaseHead::REVEAL: return REVEAL_FEATURE_DIM;
	case EPhaseHead::DOUBLE: return DOUBLE_FEATURE_DIM;
	default: return 0;
	}
}

int ExpectedPhaseOutDim(EPhaseHead Head)
{
	switch(Head)
	{
	case EPhaseHead::BID: return 8;
	case EPhaseHead::ROB: return 4;
	case EPhaseHead::REVEAL: return 4;
	case EPhaseHead::DOUBLE: return 4;
	default: return 0;
	}
}

uint32_t ReadU32(const uint8_t *p, size_t &Offset, size_t Limit)
{
	if(Offset + 4 > Limit)
		return 0;
	uint32_t V = static_cast<uint32_t>(p[Offset]) |
		(static_cast<uint32_t>(p[Offset + 1]) << 8) |
		(static_cast<uint32_t>(p[Offset + 2]) << 16) |
		(static_cast<uint32_t>(p[Offset + 3]) << 24);
	Offset += 4;
	return V;
}

int32_t ReadI32(const uint8_t *p, size_t &Offset, size_t Limit)
{
	return static_cast<int32_t>(ReadU32(p, Offset, Limit));
}

// ReadF32 removed (not needed)
bool ReadFloats(const uint8_t *p, size_t &Offset, size_t Limit, size_t Count, std::vector<float> &Out)
{
	if(Offset + Count * 4 > Limit)
		return false;
	Out.resize(Count);
	std::memcpy(Out.data(), p + Offset, Count * 4);
	Offset += Count * 4;
	return true;
}

bool ReadInt8s(const uint8_t *p, size_t &Offset, size_t Limit, size_t Count, std::vector<int8_t> &Out)
{
	if(Offset + Count > Limit)
		return false;
	Out.resize(Count);
	std::memcpy(Out.data(), p + Offset, Count);
	Offset += Count;
	return true;
}

bool ReadLinear(const uint8_t *p, size_t &Offset, size_t Limit, SQuantLinear &Layer, bool BuildTranspose = false)
{
	if(Offset + 8 > Limit)
		return false;
	const int OutDim = ReadI32(p, Offset, Limit);
	const int InDim = ReadI32(p, Offset, Limit);
	if(OutDim <= 0 || InDim <= 0 || OutDim > 4096 || InDim > 4096)
		return false;
	Layer.m_OutDim = OutDim;
	Layer.m_InDim = InDim;
	std::vector<float> Scale;
	std::vector<int8_t> QWeight;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(OutDim), Scale))
		return false;
	if(!ReadInt8s(p, Offset, Limit, static_cast<size_t>(OutDim) * InDim, QWeight))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(OutDim), Layer.m_Bias))
		return false;
	Layer.m_Weight.resize(static_cast<size_t>(OutDim) * InDim);
	for(int Row = 0; Row < OutDim; Row++)
	{
		const float S = Scale[Row];
		const int8_t *pQRow = QWeight.data() + static_cast<size_t>(Row) * InDim;
		float *pWRow = Layer.m_Weight.data() + static_cast<size_t>(Row) * InDim;
		for(int Col = 0; Col < InDim; Col++)
			pWRow[Col] = static_cast<float>(pQRow[Col]) * S;
	}
	if(BuildTranspose)
	{
		Layer.m_WeightT.resize(static_cast<size_t>(InDim) * OutDim);
		for(int Row = 0; Row < OutDim; Row++)
		{
			const float *pWRow = Layer.m_Weight.data() + static_cast<size_t>(Row) * InDim;
			for(int Col = 0; Col < InDim; Col++)
				Layer.m_WeightT[static_cast<size_t>(Col) * OutDim + Row] = pWRow[Col];
		}
	}
	return true;
}

// Pure float32 dot product over pre-dequantized weights (SIMD auto-vectorizable).
inline float DotFloatRow(const float *pW, const float *pX, int Count)
{
	float Sum0 = 0.0f;
	float Sum1 = 0.0f;
	float Sum2 = 0.0f;
	float Sum3 = 0.0f;
	int Index = 0;
	for(; Index + 4 <= Count; Index += 4)
	{
		Sum0 += pW[Index] * pX[Index];
		Sum1 += pW[Index + 1] * pX[Index + 1];
		Sum2 += pW[Index + 2] * pX[Index + 2];
		Sum3 += pW[Index + 3] * pX[Index + 3];
	}
	float Sum = (Sum0 + Sum1) + (Sum2 + Sum3);
	for(; Index < Count; Index++)
		Sum += pW[Index] * pX[Index];
	return Sum;
}

inline void ForwardLinear(const SQuantLinear &Layer, const float *pX, float *pOut)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
		pOut[Row] = DotFloatRow(pWBase + static_cast<size_t>(Row) * InDim, pX, InDim) + pBias[Row];
}

inline void ForwardLinearRelu(const SQuantLinear &Layer, const float *pX, float *pOut)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
	{
		const float V = DotFloatRow(pWBase + static_cast<size_t>(Row) * InDim, pX, InDim) + pBias[Row];
		pOut[Row] = V > 0.0f ? V : 0.0f;
	}
}

// Sparse-input linear accumulation: pOut[r] = pInit[r] + sum_{c: pX[c]!=0} pX[c] * W^T[c, r]
inline void ForwardSparseAddRelu(const SQuantLinear &Layer, const float *pX, const float *pInit, float *pOut)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
		pOut[Row] = pInit[Row] + pBias[Row];
	const float *pWT = Layer.m_WeightT.data();
	for(int Col = 0; Col < InDim; Col++)
	{
		const float X = pX[Col];
		if(X == 0.0f)
			continue;
		const float *pCol = pWT + static_cast<size_t>(Col) * OutDim;
		if(X == 1.0f)
		{
			for(int Row = 0; Row < OutDim; Row++)
				pOut[Row] += pCol[Row];
		}
		else
		{
			for(int Row = 0; Row < OutDim; Row++)
				pOut[Row] += X * pCol[Row];
		}
	}
	for(int Row = 0; Row < OutDim; Row++)
	{
		if(pOut[Row] < 0.0f)
			pOut[Row] = 0.0f;
	}
}

// 4-action tiled GEMM: loads each weight row once from cache and dots against 4 action vectors.
inline void ForwardLinearRelu4(const SQuantLinear &Layer,
	const float *pX0, const float *pX1, const float *pX2, const float *pX3,
	float *pO0, float *pO1, float *pO2, float *pO3)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
	{
		const float *pW = pWBase + static_cast<size_t>(Row) * InDim;
		float S0 = pBias[Row];
		float S1 = pBias[Row];
		float S2 = pBias[Row];
		float S3 = pBias[Row];
		for(int Col = 0; Col < InDim; Col++)
		{
			const float W = pW[Col];
			S0 += W * pX0[Col];
			S1 += W * pX1[Col];
			S2 += W * pX2[Col];
			S3 += W * pX3[Col];
		}
		pO0[Row] = S0 > 0.0f ? S0 : 0.0f;
		pO1[Row] = S1 > 0.0f ? S1 : 0.0f;
		pO2[Row] = S2 > 0.0f ? S2 : 0.0f;
		pO3[Row] = S3 > 0.0f ? S3 : 0.0f;
	}
}

inline void ForwardLinearResidualRelu4(const SQuantLinear &Layer,
	const float *pX0, const float *pX1, const float *pX2, const float *pX3,
	const float *pRes0, const float *pRes1, const float *pRes2, const float *pRes3,
	float *pO0, float *pO1, float *pO2, float *pO3)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
	{
		const float *pW = pWBase + static_cast<size_t>(Row) * InDim;
		float S0 = pBias[Row] + pRes0[Row];
		float S1 = pBias[Row] + pRes1[Row];
		float S2 = pBias[Row] + pRes2[Row];
		float S3 = pBias[Row] + pRes3[Row];
		for(int Col = 0; Col < InDim; Col++)
		{
			const float W = pW[Col];
			S0 += W * pX0[Col];
			S1 += W * pX1[Col];
			S2 += W * pX2[Col];
			S3 += W * pX3[Col];
		}
		pO0[Row] = S0 > 0.0f ? S0 : 0.0f;
		pO1[Row] = S1 > 0.0f ? S1 : 0.0f;
		pO2[Row] = S2 > 0.0f ? S2 : 0.0f;
		pO3[Row] = S3 > 0.0f ? S3 : 0.0f;
	}
}

inline float Sigmoid(float X)
{
	return 1.0f / (1.0f + std::exp(-X));
}

void ForwardLSTM(const SQuantLstm &Lstm, const float *pZ, float *pOutH)
{
	float H[LSTM_HID] = {};
	float C[LSTM_HID] = {};
	float Gates[LSTM_GATES];
	const float *pWIhT = Lstm.m_WeightIhT.data();
	const float *pWHh = Lstm.m_WeightHh.data();
	const float *pBias = Lstm.m_Bias.data();
	for(int Step = 0; Step < HIST_STEPS; Step++)
	{
		const float *pX = pZ + Step * LSTM_IN;
		std::memcpy(Gates, pBias, sizeof(Gates));
		for(int Col = 0; Col < LSTM_IN; Col++)
		{
			const float X = pX[Col];
			if(X == 0.0f)
				continue;
			const float *pCol = pWIhT + static_cast<size_t>(Col) * LSTM_GATES;
			if(X == 1.0f)
			{
				for(int Gate = 0; Gate < LSTM_GATES; Gate++)
					Gates[Gate] += pCol[Gate];
			}
			else
			{
				for(int Gate = 0; Gate < LSTM_GATES; Gate++)
					Gates[Gate] += X * pCol[Gate];
			}
		}
		if(Step > 0)
		{
			for(int Gate = 0; Gate < LSTM_GATES; Gate++)
				Gates[Gate] += DotFloatRow(pWHh + static_cast<size_t>(Gate) * LSTM_HID, H, LSTM_HID);
		}
		for(int Unit = 0; Unit < LSTM_HID; Unit++)
		{
			const float I = Sigmoid(Gates[Unit]);
			const float F = Sigmoid(Gates[LSTM_HID + Unit]);
			const float G = std::tanh(Gates[LSTM_HID * 2 + Unit]);
			const float O = Sigmoid(Gates[LSTM_HID * 3 + Unit]);
			C[Unit] = F * C[Unit] + I * G;
			H[Unit] = O * std::tanh(C[Unit]);
		}
	}
	std::memcpy(pOutH, H, sizeof(H));
}

} // namespace

uint32_t ComputeCrc32(const uint8_t *pData, size_t Size)
{
	uint32_t Crc = 0xFFFFFFFFu;
	for(size_t Index = 0; Index < Size; Index++)
	{
		Crc ^= pData[Index];
		for(int Bit = 0; Bit < 8; Bit++)
			Crc = (Crc >> 1) ^ (0xEDB88320u & (0u - (Crc & 1u)));
	}
	return ~Crc;
}

struct CBotNeuralModel::SImpl
{
	int m_Version = 1;
	std::vector<SRoleModel> m_aRoles;
	bool m_HasPhases = false;
	SPhaseModel m_aPhases[static_cast<int>(EPhaseHead::COUNT)];
};

CBotNeuralModel::CBotNeuralModel() : m_pImpl(new SImpl()) {}
CBotNeuralModel::~CBotNeuralModel() = default;

int CBotNeuralModel::FormatVersion() const
{
	return m_pImpl->m_Version;
}

int CBotNeuralModel::NumRoles() const
{
	return static_cast<int>(m_pImpl->m_aRoles.size());
}

int CBotNeuralModel::StateDim(int Role) const
{
	if(Role < 0 || Role >= NumRoles())
		return 0;
	return m_pImpl->m_aRoles[Role].m_StateDim;
}

bool CBotNeuralModel::HasPhaseModels() const
{
	return m_pImpl->m_HasPhases;
}

int CBotNeuralModel::PhaseInDim(EPhaseHead Head) const
{
	const int Idx = static_cast<int>(Head);
	if(!m_pImpl->m_HasPhases || Idx < 0 || Idx >= static_cast<int>(EPhaseHead::COUNT))
		return 0;
	return m_pImpl->m_aPhases[Idx].m_InDim;
}

int CBotNeuralModel::PhaseOutDim(EPhaseHead Head) const
{
	const int Idx = static_cast<int>(Head);
	if(!m_pImpl->m_HasPhases || Idx < 0 || Idx >= static_cast<int>(EPhaseHead::COUNT))
		return 0;
	return m_pImpl->m_aPhases[Idx].m_OutDim;
}

bool CBotNeuralModel::EvaluatePhaseRaw(EPhaseHead Head, const float *pFeatures, float *pOutValues) const
{
	const int Idx = static_cast<int>(Head);
	if(!m_pImpl->m_HasPhases || Idx < 0 || Idx >= static_cast<int>(EPhaseHead::COUNT) || !pFeatures || !pOutValues)
		return false;
	const SPhaseModel &M = m_pImpl->m_aPhases[Idx];
	if(M.m_InDim <= 0 || M.m_OutDim <= 0)
		return false;

	float H0[PHASE_HIDDEN_DIM];
	ForwardLinearRelu(M.m_fc1, pFeatures, H0);

	float Tmp[PHASE_HIDDEN_DIM];
	float H1[PHASE_HIDDEN_DIM];
	ForwardLinearRelu(M.m_b1_fc1, H0, Tmp);
	ForwardLinear(M.m_b1_fc2, Tmp, H1);
	for(int Index = 0; Index < PHASE_HIDDEN_DIM; Index++)
	{
		const float V = H0[Index] + H1[Index];
		H1[Index] = V > 0.0f ? V : 0.0f;
	}
	ForwardLinear(M.m_fc_out, H1, pOutValues);
	return true;
}

bool CBotNeuralModel::EvaluateRaw(int Role, const float *pZ, const float *pXState,
	const float *pActionsExt, int NumActions, float *pOutQ) const
{
	if(Role < 0 || Role >= NumRoles() || NumActions <= 0 || !pZ || !pXState || !pActionsExt || !pOutQ)
		return false;
	const SRoleModel &M = m_pImpl->m_aRoles[Role];

	float H[LSTM_HID];
	ForwardLSTM(M.m_Lstm, pZ, H);

	float aInput[LSTM_HID + 512];
	std::memcpy(aInput, H, sizeof(H));
	const int StateDim = M.m_StateDim;
	std::memcpy(aInput + LSTM_HID, pXState, sizeof(float) * StateDim);

	float S0[TRUNK_DIM];
	ForwardLinearRelu(M.m_s_in, aInput, S0);

	float Tmp[TRUNK_DIM];
	float S1[TRUNK_DIM];
	ForwardLinearRelu(M.m_s_b1_fc1, S0, Tmp);
	ForwardLinear(M.m_s_b1_fc2, Tmp, S1);
	for(int Index = 0; Index < TRUNK_DIM; Index++)
		S1[Index] = S0[Index] + S1[Index] > 0.0f ? S0[Index] + S1[Index] : 0.0f;

	float S2[TRUNK_DIM];
	ForwardLinearRelu(M.m_s_b2_fc1, S1, Tmp);
	ForwardLinear(M.m_s_b2_fc2, Tmp, S2);
	for(int Index = 0; Index < TRUNK_DIM; Index++)
		S2[Index] = S1[Index] + S2[Index] > 0.0f ? S1[Index] + S2[Index] : 0.0f;

	float SProj[ACT_DIM];
	ForwardLinear(M.m_s_proj, S2, SProj);

	int Act = 0;
	for(; Act + 4 <= NumActions; Act += 4)
	{
		float A1[4][ACT_DIM];
		for(int b = 0; b < 4; b++)
		{
			const float *pAction = pActionsExt + static_cast<size_t>(Act + b) * ACTION_EXT_DIM;
			ForwardSparseAddRelu(M.m_a_fc1, pAction, SProj, A1[b]);
		}
		float A2[4][ACT_DIM];
		ForwardLinearRelu4(M.m_a_fc2, A1[0], A1[1], A1[2], A1[3], A2[0], A2[1], A2[2], A2[3]);
		float A3[4][ACT_DIM];
		ForwardLinearResidualRelu4(M.m_a_fc3, A2[0], A2[1], A2[2], A2[3],
			A1[0], A1[1], A1[2], A1[3], A3[0], A3[1], A3[2], A3[3]);
		for(int b = 0; b < 4; b++)
		{
			float Out[2];
			ForwardLinear(M.m_a_out, A3[b], Out);
			pOutQ[(Act + b) * 2 + 0] = Out[0];
			pOutQ[(Act + b) * 2 + 1] = Out[1];
		}
	}
	for(; Act < NumActions; Act++)
	{
		const float *pAction = pActionsExt + static_cast<size_t>(Act) * ACTION_EXT_DIM;
		float A1[ACT_DIM];
		ForwardSparseAddRelu(M.m_a_fc1, pAction, SProj, A1);
		float A2[ACT_DIM];
		ForwardLinearRelu(M.m_a_fc2, A1, A2);
		float A3Tmp[ACT_DIM];
		ForwardLinear(M.m_a_fc3, A2, A3Tmp);
		float A3[ACT_DIM];
		for(int Index = 0; Index < ACT_DIM; Index++)
		{
			const float V = A1[Index] + A3Tmp[Index];
			A3[Index] = V > 0.0f ? V : 0.0f;
		}
		float Out[2];
		ForwardLinear(M.m_a_out, A3, Out);
		pOutQ[Act * 2 + 0] = Out[0];
		pOutQ[Act * 2 + 1] = Out[1];
	}
	return true;
}

void CountsToArrayNN(const int *pCounts, float *pOut)
{
	for(int Rank = 0; Rank < 13; Rank++)
	{
		const int Count = std::max(0, std::min(4, pCounts[Rank]));
		for(int Suit = 0; Suit < 4; Suit++)
			pOut[Rank * 4 + Suit] = Suit < Count ? 1.0f : 0.0f;
	}
	pOut[52] = pCounts[RANK_BLACK_JOKER] > 0 ? 1.0f : 0.0f;
	pOut[53] = pCounts[RANK_RED_JOKER] > 0 ? 1.0f : 0.0f;
}

void CardsToArrayNN(const CCardList &Cards, float *pOut)
{
	int aCounts[15] = {};
	for(const CCard &Card : Cards)
	{
		if(Card.m_Rank < RANK_COUNT)
			aCounts[Card.m_Rank]++;
	}
	CountsToArrayNN(aCounts, pOut);
}

int DouZeroRoleNN(int Seat, int LandlordSeat, int SeatCount)
{
	if(Seat == LandlordSeat)
		return 0;
	if(SeatCount != 3)
		return 1;
	return Seat == (LandlordSeat + 1) % SeatCount ? 1 : 2;
}

int DouZeroSeatOfRoleNN(int Role, int LandlordSeat, int SeatCount)
{
	if(Role == 0)
		return LandlordSeat;
	if(Role == 1)
		return (LandlordSeat + 1) % SeatCount;
	return (LandlordSeat + 2) % SeatCount;
}

bool IsTeammateNN(int A, int B, int LandlordSeat)
{
	return A != B && A != LandlordSeat && B != LandlordSeat;
}

void FillZNN(const CBotObservation &Observation, float *pZ)
{
	for(int Index = 0; Index < HIST_STEPS * LSTM_IN; Index++)
		pZ[Index] = 0.0f;
	float aHistory[15 * 54];
	int MoveCount = 0;
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::PLAY && Rec.m_Type != EActionType::PASS)
			continue;
		if(MoveCount >= 15)
		{
			std::memmove(aHistory, aHistory + 54, sizeof(float) * 14 * 54);
			MoveCount = 14;
		}
		float *pSlot = aHistory + MoveCount * 54;
		if(Rec.m_Type == EActionType::PLAY)
			CardsToArrayNN(Rec.m_Cards, pSlot);
		else
		{
			for(int Index = 0; Index < 54; Index++)
				pSlot[Index] = 0.0f;
		}
		MoveCount++;
	}
	const int Pad = 15 - MoveCount;
	for(int Move = 0; Move < MoveCount; Move++)
	{
		for(int Index = 0; Index < 54; Index++)
			pZ[(Pad + Move) * 54 + Index] = aHistory[Move * 54 + Index];
	}
}

void FillDZStateNN(const CBotObservation &Observation, float *pOut, int Role)
{
	const int SeatCount = Observation.m_SeatCount;
	const int L = Observation.m_LandlordSeat;
	const int LDown = DouZeroSeatOfRoleNN(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRoleNN(2, L, SeatCount);
	const int Mate = Role == 1 ? LUp : LDown;
	for(int Index = 0; Index < 484; Index++)
		pOut[Index] = 0.0f;

	int aPlayedCounts[3][15] = {};
	int aLastMoveCounts[3][15] = {};
	int aTotalPlayed[15] = {};
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::PLAY && Rec.m_Type != EActionType::PASS)
			continue;
		if(Rec.m_Seat < 0 || Rec.m_Seat >= 3)
			continue;
		if(Rec.m_Type == EActionType::PLAY)
		{
			for(int Rank = 0; Rank < 15; Rank++)
				aLastMoveCounts[Rec.m_Seat][Rank] = 0;
			for(const CCard &Card : Rec.m_Cards)
			{
				aPlayedCounts[Rec.m_Seat][Card.m_Rank]++;
				aTotalPlayed[Card.m_Rank]++;
				aLastMoveCounts[Rec.m_Seat][Card.m_Rank]++;
			}
		}
		else
		{
			for(int Rank = 0; Rank < 15; Rank++)
				aLastMoveCounts[Rec.m_Seat][Rank] = 0;
		}
	}

	int aMyCounts[15] = {};
	float aMyHand[54];
	CardsToArrayNN(Observation.m_Hand, aMyHand);
	for(const CCard &Card : Observation.m_Hand)
		aMyCounts[Card.m_Rank]++;

	int aOtherCounts[15] = {};
	for(int Rank = 0; Rank < 15; Rank++)
	{
		const int DeckCount = Rank < 13 ? 4 : 1;
		aOtherCounts[Rank] = std::max(0, DeckCount - aMyCounts[Rank] - aTotalPlayed[Rank]);
	}
	float aOtherHand[54];
	CountsToArrayNN(aOtherCounts, aOtherHand);

	float aLastAction[54] = {};
	if(!Observation.m_RoundOpen)
		CardsToArrayNN(Observation.m_LastPlay.m_Cards, aLastAction);

	float aPlayedL[54], aPlayedLDown[54], aPlayedLUp[54], aPlayedMate[54];
	float aLastMoveL[54], aLastMoveMate[54];
	CountsToArrayNN(aPlayedCounts[L], aPlayedL);
	CountsToArrayNN(aPlayedCounts[LDown], aPlayedLDown);
	CountsToArrayNN(aPlayedCounts[LUp], aPlayedLUp);
	CountsToArrayNN(aPlayedCounts[Mate], aPlayedMate);
	CountsToArrayNN(aLastMoveCounts[L], aLastMoveL);
	CountsToArrayNN(aLastMoveCounts[Mate], aLastMoveMate);

	int Offset = 0;
	auto Append54 = [&](const float *pSrc) {
		for(int Index = 0; Index < 54; Index++)
			pOut[Offset + Index] = pSrc[Index];
		Offset += 54;
	};
	auto AppendOneHot = [&](int Count, int MaxCards) {
		const int Clamped = std::max(1, std::min(MaxCards, Count));
		pOut[Offset + Clamped - 1] = 1.0f;
		Offset += MaxCards;
	};
	if(Role == 0)
	{
		Append54(aMyHand);
		Append54(aOtherHand);
		Append54(aLastAction);
		Append54(aPlayedLUp);
		Append54(aPlayedLDown);
		AppendOneHot(Observation.m_aHandCounts[LUp], 17);
		AppendOneHot(Observation.m_aHandCounts[LDown], 17);
		const int Bombs = std::max(0, std::min(14, Observation.m_BombCount));
		pOut[Offset + Bombs] = 1.0f;
	}
	else
	{
		Append54(aMyHand);
		Append54(aOtherHand);
		Append54(aPlayedL);
		Append54(aPlayedMate);
		Append54(aLastAction);
		Append54(aLastMoveL);
		Append54(aLastMoveMate);
		AppendOneHot(Observation.m_aHandCounts[L], 20);
		AppendOneHot(Observation.m_aHandCounts[Mate], 17);
		const int Bombs = std::max(0, std::min(14, Observation.m_BombCount));
		pOut[Offset + Bombs] = 1.0f;
	}
}

void FillExtContextNN(const CBotObservation &Observation, float *pOut, int Role)
{
	for(int Index = 0; Index < 60; Index++)
		pOut[Index] = 0.0f;
	const int Seat = Observation.m_Seat;
	const int L = Observation.m_LandlordSeat;
	const int SeatCount = Observation.m_SeatCount;
	const int LDown = DouZeroSeatOfRoleNN(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRoleNN(2, L, SeatCount);

	if(Role != 0)
	{
		if(Observation.m_aRevealed[L] && !Observation.m_aPublicHands[L].empty())
		{
			CardsToArrayNN(Observation.m_aPublicHands[L], &pOut[0]);
		}
		else if(Observation.m_BottomPublic && !Observation.m_BottomCards.empty())
		{
			CCardList Remaining;
			for(const CCard &Card : Observation.m_BottomCards)
			{
				bool Played = false;
				for(const CActionRecord &Rec : Observation.m_aHistory)
				{
					if(Rec.m_Type != EActionType::PLAY)
						continue;
					if(std::find(Rec.m_Cards.begin(), Rec.m_Cards.end(), Card) != Rec.m_Cards.end())
					{
						Played = true;
						break;
					}
				}
				if(!Played)
					Remaining.push_back(Card);
			}
			CardsToArrayNN(Remaining, &pOut[0]);
		}
		pOut[54] = Observation.m_aRevealed[L] ? 1.0f : 0.0f;
	}
	else
	{
		pOut[58] = Observation.m_aRevealed[L] ? 1.0f : 0.0f;
	}
	pOut[55] = Observation.m_aDoubled[L] ? 1.0f : 0.0f;
	pOut[56] = Observation.m_aDoubled[LDown] ? 1.0f : 0.0f;
	pOut[57] = Observation.m_aDoubled[LUp] ? 1.0f : 0.0f;
	if(Role != 0 && !Observation.m_RoundOpen && Observation.m_LastPlaySeat >= 0)
		pOut[58] = IsTeammateNN(Observation.m_LastPlaySeat, Seat, L) ? 1.0f : 0.0f;
	pOut[59] = Observation.m_RoundOpen ? 1.0f : 0.0f;
}

void ExtractNeuralState(const CBotObservation &Observation, float *pZ, float *pXState, int *pRoleOut)
{
	const int Role = DouZeroRoleNN(Observation.m_Seat, Observation.m_LandlordSeat, Observation.m_SeatCount);
	if(pRoleOut)
		*pRoleOut = Role;
	FillZNN(Observation, pZ);
	float aBase[484];
	FillDZStateNN(Observation, aBase, Role);
	const int BaseDim = Role == 0 ? 319 : 430;
	std::memcpy(pXState, aBase, sizeof(float) * BaseDim);
	float aExt[60];
	FillExtContextNN(Observation, aExt, Role);
	std::memcpy(pXState + BaseDim, aExt, sizeof(float) * 60);
}

void ExtractNeuralAction(const CBotObservation &Observation, const CPlay &Play, bool Pass, float *pActionOut)
{
	int aHandCounts[15] = {};
	for(const CCard &Card : Observation.m_Hand)
		aHandCounts[Card.m_Rank]++;

	float aRemove[15] = {};
	if(!Pass)
	{
		for(const CCard &Card : Play.m_Cards)
			aRemove[Card.m_Rank] += 1.0f;
	}
	for(int Index = 0; Index < 54; Index++)
		pActionOut[Index] = 0.0f;
	if(!Pass)
		CardsToArrayNN(Play.m_Cards, pActionOut);

	int aAfter[15];
	for(int Rank = 0; Rank < 15; Rank++)
		aAfter[Rank] = aHandCounts[Rank] - static_cast<int>(aRemove[Rank]);
	CountsToArrayNN(aAfter, pActionOut + 54);

	for(int Index = 0; Index < 15; Index++)
		pActionOut[108 + Index] = 0.0f;
	if(Pass)
		pActionOut[108] = 1.0f;
	else if(Play.m_Combination <= 14)
		pActionOut[108 + static_cast<int>(Play.m_Combination)] = 1.0f;
	pActionOut[123] = (!Pass && static_cast<int>(Play.m_Cards.size()) == static_cast<int>(Observation.m_Hand.size())) ? 1.0f : 0.0f;
}

bool CBotNeuralModel::EvaluateObservation(const CBotObservation &Observation,
	const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
	std::vector<SNeuralActionEval> &Out, std::string *pError) const
{
	const int Num = static_cast<int>(CandidatePlays.size());
	if(Num <= 0 || static_cast<int>(CandidateIsPass.size()) != Num)
	{
		if(pError)
			*pError = "invalid candidate count";
		return false;
	}
	int Role = 0;
	float aZ[HIST_STEPS * LSTM_IN];
	float aXState[490];
	ExtractNeuralState(Observation, aZ, aXState, &Role);
	if(Role < 0 || Role >= NumRoles())
	{
		if(pError)
			*pError = "invalid role";
		return false;
	}
	std::vector<float> Actions(static_cast<size_t>(Num) * ACTION_EXT_DIM, 0.0f);
	for(int Index = 0; Index < Num; Index++)
		ExtractNeuralAction(Observation, CandidatePlays[Index], CandidateIsPass[Index] != 0,
			Actions.data() + static_cast<size_t>(Index) * ACTION_EXT_DIM);
	std::vector<float> Q(static_cast<size_t>(Num) * 2, 0.0f);
	if(!EvaluateRaw(Role, aZ, aXState, Actions.data(), Num, Q.data()))
	{
		if(pError)
			*pError = "evaluate failed";
		return false;
	}
	Out.resize(Num);
	for(int Index = 0; Index < Num; Index++)
	{
		Out[Index].m_Wp = static_cast<double>(Q[Index * 2 + 0]);
		Out[Index].m_Adp = static_cast<double>(Q[Index * 2 + 1]);
	}
	return true;
}

namespace
{
void FillHandSummaryNN(const CCardList &Hand, float *pOut)
{
	for(int Index = 0; Index < 96; Index++)
		pOut[Index] = 0.0f;

	int aCounts[15] = {};
	for(const CCard &Card : Hand)
	{
		if(Card.m_Rank < RANK_COUNT)
			aCounts[Card.m_Rank]++;
	}
	CountsToArrayNN(aCounts, pOut);

	for(int Rank = 0; Rank < 13; Rank++)
		pOut[54 + Rank] = static_cast<float>(aCounts[Rank]) / 4.0f;
	pOut[54 + 13] = static_cast<float>(aCounts[RANK_BLACK_JOKER]);
	pOut[54 + 14] = static_cast<float>(aCounts[RANK_RED_JOKER]);

	const int EstPlays = EstimateRemainingPlays(Hand);
	const int Strength = HandStrength(Hand);
	pOut[69] = static_cast<float>(EstPlays) / 12.0f;
	pOut[70] = static_cast<float>(Strength) / 40.0f;
	pOut[71] = static_cast<float>(Hand.size()) / 20.0f;

	int Singles = 0;
	int Pairs = 0;
	int Trios = 0;
	int Bombs = 0;
	for(int Rank = 0; Rank < 15; Rank++)
	{
		if(aCounts[Rank] == 1)
			Singles++;
		else if(aCounts[Rank] == 2)
			Pairs++;
		else if(aCounts[Rank] == 3)
			Trios++;
		else if(aCounts[Rank] == 4)
			Bombs++;
	}
	pOut[72] = static_cast<float>(Singles) / 15.0f;
	pOut[73] = static_cast<float>(Pairs) / 10.0f;
	pOut[74] = static_cast<float>(Trios) / 6.0f;
	pOut[75] = static_cast<float>(Bombs) / 4.0f;

	const bool HasBlack = aCounts[RANK_BLACK_JOKER] > 0;
	const bool HasRed = aCounts[RANK_RED_JOKER] > 0;
	const bool HasRocket = HasBlack && HasRed;
	pOut[76] = HasRocket ? 1.0f : 0.0f;
	pOut[77] = HasRed ? 1.0f : 0.0f;
	pOut[78] = HasBlack ? 1.0f : 0.0f;

	const int Twos = aCounts[RANK_TWO];
	const int Aces = aCounts[RANK_ACE];
	const int Kings = aCounts[RANK_KING];
	const int Jokers = (HasBlack ? 1 : 0) + (HasRed ? 1 : 0);
	pOut[79] = static_cast<float>(Twos) / 4.0f;
	pOut[80] = static_cast<float>(Aces) / 4.0f;
	pOut[81] = static_cast<float>(Kings) / 4.0f;
	pOut[82] = static_cast<float>(Aces + Twos + Jokers) / 10.0f;

	bool aInStraight[12] = {};
	bool aInPairStraight[12] = {};
	int MaxStraight = 0;
	int MaxPairStraight = 0;
	int MaxAirplane = 0;

	for(int Start = 0; Start < 12;)
	{
		if(aCounts[Start] < 1)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && aCounts[End + 1] >= 1)
			End++;
		const int Len = End - Start + 1;
		if(Len >= 5)
		{
			MaxStraight = std::max(MaxStraight, Len);
			for(int Rank = std::max(0, Start); Rank <= std::min(11, End); Rank++)
				aInStraight[Rank] = true;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(aCounts[Start] < 2)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && aCounts[End + 1] >= 2)
			End++;
		const int Len = End - Start + 1;
		if(Len >= 3)
		{
			MaxPairStraight = std::max(MaxPairStraight, Len);
			for(int Rank = std::max(0, Start); Rank <= std::min(11, End); Rank++)
				aInPairStraight[Rank] = true;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(aCounts[Start] < 3)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && aCounts[End + 1] >= 3)
			End++;
		const int Len = End - Start + 1;
		if(Len >= 2)
			MaxAirplane = std::max(MaxAirplane, Len);
		Start = End + 1;
	}

	pOut[83] = static_cast<float>(MaxStraight) / 12.0f;
	pOut[84] = static_cast<float>(MaxPairStraight) / 10.0f;
	pOut[85] = static_cast<float>(MaxAirplane) / 6.0f;

	int LowSingles = 0;
	int LowPairs = 0;
	for(int Rank = 0; Rank <= 7; Rank++)
	{
		if(aCounts[Rank] == 1 && !aInStraight[Rank])
			LowSingles++;
		else if(aCounts[Rank] == 2 && !aInPairStraight[Rank])
			LowPairs++;
	}
	pOut[86] = static_cast<float>(LowSingles) / 10.0f;
	pOut[87] = static_cast<float>(LowPairs) / 8.0f;
	pOut[88] = static_cast<float>(Trios - LowSingles - LowPairs) / 6.0f;
	pOut[89] = (3.0f * static_cast<float>(HasRed ? 1 : 0) +
		2.0f * static_cast<float>(HasBlack ? 1 : 0) +
		1.5f * static_cast<float>(Twos) +
		0.6f * static_cast<float>(Aces) +
		2.5f * static_cast<float>(Bombs)) / 10.0f;

	int HighTrios = 0;
	int HighPairs = 0;
	for(int Rank = 8; Rank <= 12; Rank++)
	{
		if(aCounts[Rank] >= 3)
			HighTrios++;
		else if(aCounts[Rank] == 2)
			HighPairs++;
	}
	pOut[90] = static_cast<float>(HighTrios) / 4.0f;
	pOut[91] = static_cast<float>(HighPairs) / 5.0f;

	int ConnectedCards = 0;
	int VoidRanks = 0;
	int TinySingles = 0;
	for(int Rank = 0; Rank < 12; Rank++)
	{
		if(aInStraight[Rank] || aInPairStraight[Rank])
			ConnectedCards += aCounts[Rank];
		if(aCounts[Rank] == 0)
			VoidRanks++;
		if(Rank <= 4 && aCounts[Rank] == 1 && !aInStraight[Rank])
			TinySingles++;
	}
	pOut[92] = static_cast<float>(ConnectedCards) / 20.0f;
	pOut[93] = static_cast<float>(VoidRanks) / 12.0f;
	pOut[94] = static_cast<float>(TinySingles) / 5.0f;
	pOut[95] = static_cast<float>(Bombs + (HasRocket ? 1 : 0)) / 4.0f;
}

float SafeLog2Mult(int MaxMult)
{
	return std::log2(static_cast<float>(std::max(1, MaxMult))) / 10.0f;
}

int BidBucket4(int BidVal)
{
	if(BidVal < 0)
		return 0;
	return std::min(3, BidVal + 1);
}

int BidBucket5(int BidVal)
{
	if(BidVal < 0)
		return 0;
	return std::min(4, BidVal + 1);
}
} // namespace

void ExtractBidFeatures(const CBotObservation &Observation, float *pOut)
{
	for(int Index = 0; Index < BID_FEATURE_DIM; Index++)
		pOut[Index] = 0.0f;
	FillHandSummaryNN(Observation.m_Hand, pOut);

	int aSeatBid[3] = {-1, -1, -1};
	int BidCount = 0;
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type != EActionType::BID)
			continue;
		if(Rec.m_Seat >= 0 && Rec.m_Seat < 3)
			aSeatBid[Rec.m_Seat] = Rec.m_Value;
		BidCount++;
	}
	const int Seat = std::max(0, std::min(2, Observation.m_Seat));
	const int Prev1 = (Seat + 2) % 3;
	const int Prev2 = (Seat + 1) % 3;

	const int Pos = std::max(0, std::min(2, BidCount));
	pOut[96 + Pos] = 1.0f;

	const int Highest = std::max(0, std::min(2, Observation.m_HighestBid));
	pOut[99 + Highest] = 1.0f;

	pOut[102 + BidBucket4(aSeatBid[Prev1])] = 1.0f;
	pOut[106 + BidBucket4(aSeatBid[Prev2])] = 1.0f;

	pOut[110] = 1.0f;
	pOut[111] = Observation.m_HighestBid < 1 ? 1.0f : 0.0f;
	pOut[112] = Observation.m_HighestBid < 2 ? 1.0f : 0.0f;
	pOut[113] = Observation.m_HighestBid < 3 ? 1.0f : 0.0f;

	pOut[114] = Observation.m_RobEnabled ? 1.0f : 0.0f;
	pOut[115] = Observation.m_RevealEnabled ? 1.0f : 0.0f;
	pOut[116] = Observation.m_FarmerDoubleEnabled ? 1.0f : 0.0f;
	pOut[117] = SafeLog2Mult(Observation.m_MaxMultiplier);
	pOut[118] = static_cast<float>(2 - Pos) / 2.0f;
	pOut[119] = (BidCount == 2 && Observation.m_HighestBid == 0) ? 1.0f : 0.0f;
}

void ExtractRobFeatures(const CBotObservation &Observation, float *pOut)
{
	for(int Index = 0; Index < ROB_FEATURE_DIM; Index++)
		pOut[Index] = 0.0f;
	FillHandSummaryNN(Observation.m_Hand, pOut);

	int aSeatBid[3] = {-1, -1, -1};
	int RobCount = 0;
	int RobTurns = 0;
	int FirstRobbed = -1;
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type == EActionType::BID && Rec.m_Seat >= 0 && Rec.m_Seat < 3)
			aSeatBid[Rec.m_Seat] = Rec.m_Value;
		else if(Rec.m_Type == EActionType::ROB)
		{
			if(RobTurns == 0)
				FirstRobbed = 1;
			RobCount++;
			RobTurns++;
		}
		else if(Rec.m_Type == EActionType::DECLINE_ROB)
		{
			if(RobTurns == 0)
				FirstRobbed = 0;
			RobTurns++;
		}
	}

	const int Seat = std::max(0, std::min(2, Observation.m_Seat));
	const int NextSeat = (Seat + 1) % 3;
	const int PrevSeat = (Seat + 2) % 3;

	const int HighestIdx = std::max(1, std::min(3, Observation.m_HighestBid)) - 1;
	pOut[96 + HighestIdx] = 1.0f;
	pOut[99 + std::max(0, std::min(2, RobCount))] = 1.0f;
	pOut[102 + std::max(0, std::min(1, RobTurns))] = 1.0f;

	pOut[104 + BidBucket4(aSeatBid[Seat])] = 1.0f;
	pOut[108 + BidBucket5(aSeatBid[NextSeat])] = 1.0f;
	pOut[113 + BidBucket5(aSeatBid[PrevSeat])] = 1.0f;

	if(Observation.m_LandlordCandidate == NextSeat)
		pOut[118] = 1.0f;
	else if(Observation.m_LandlordCandidate == PrevSeat)
		pOut[119] = 1.0f;

	const int FirstBucket = FirstRobbed < 0 ? 0 : (FirstRobbed == 0 ? 1 : 2);
	pOut[120 + FirstBucket] = 1.0f;

	const int MaxMult = std::max(1, Observation.m_MaxMultiplier);
	const int CurMult = std::min(MaxMult, std::max(1, Observation.m_HighestBid) * (1 << std::min(3, RobCount)));
	pOut[123] = Observation.m_RevealEnabled ? 1.0f : 0.0f;
	pOut[124] = Observation.m_FarmerDoubleEnabled ? 1.0f : 0.0f;
	pOut[125] = SafeLog2Mult(MaxMult);
	pOut[126] = static_cast<float>(CurMult) / 12.0f;
	pOut[127] = (RobTurns == 0) ? 1.0f : 0.0f;
}

void ExtractRevealFeatures(const CBotObservation &Observation, float *pOut)
{
	for(int Index = 0; Index < REVEAL_FEATURE_DIM; Index++)
		pOut[Index] = 0.0f;
	FillHandSummaryNN(Observation.m_Hand, pOut);

	if(Observation.m_BottomPublic && !Observation.m_BottomCards.empty())
		CardsToArrayNN(Observation.m_BottomCards, pOut + 96);

	int aSeatBid[3] = {-1, -1, -1};
	bool aSeatRobbed[3] = {};
	int RobCount = 0;
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type == EActionType::BID && Rec.m_Seat >= 0 && Rec.m_Seat < 3)
			aSeatBid[Rec.m_Seat] = Rec.m_Value;
		else if(Rec.m_Type == EActionType::ROB)
		{
			if(Rec.m_Seat >= 0 && Rec.m_Seat < 3)
				aSeatRobbed[Rec.m_Seat] = true;
			RobCount++;
		}
	}

	const int Seat = std::max(0, std::min(2, Observation.m_Seat));
	const int Down = (Seat + 1) % 3;
	const int Up = (Seat + 2) % 3;

	const int HighestIdx = std::max(1, std::min(3, Observation.m_HighestBid)) - 1;
	pOut[150 + HighestIdx] = 1.0f;
	pOut[153 + std::max(0, std::min(2, RobCount))] = 1.0f;

	pOut[156 + BidBucket5(aSeatBid[Down])] = 1.0f;
	pOut[161] = aSeatRobbed[Down] ? 1.0f : 0.0f;
	pOut[162 + BidBucket5(aSeatBid[Up])] = 1.0f;
	pOut[167] = aSeatRobbed[Up] ? 1.0f : 0.0f;

	pOut[168] = aSeatRobbed[Seat] ? 0.0f : 1.0f;
	pOut[169] = aSeatRobbed[Seat] ? 1.0f : 0.0f;

	const int MaxMult = std::max(1, Observation.m_MaxMultiplier);
	const int CurMult = std::min(MaxMult, std::max(1, Observation.m_HighestBid) * (1 << std::min(3, RobCount)));
	pOut[170] = Observation.m_FarmerDoubleEnabled ? 1.0f : 0.0f;
	pOut[171] = SafeLog2Mult(MaxMult);
	pOut[172] = static_cast<float>(CurMult) / 16.0f;
	pOut[173] = (CurMult * 2 > MaxMult) ? 1.0f : 0.0f;
	pOut[174] = std::log2(std::max(1.0f, static_cast<float>(MaxMult) / static_cast<float>(std::max(1, CurMult)))) / 6.0f;
	pOut[175] = Observation.m_CanReveal ? 1.0f : 0.0f;
}

void ExtractDoubleFeatures(const CBotObservation &Observation, float *pOut)
{
	for(int Index = 0; Index < DOUBLE_FEATURE_DIM; Index++)
		pOut[Index] = 0.0f;
	FillHandSummaryNN(Observation.m_Hand, pOut);

	if(Observation.m_BottomPublic && !Observation.m_BottomCards.empty())
		CardsToArrayNN(Observation.m_BottomCards, pOut + 96);

	const int Seat = Observation.m_Seat;
	const int L = Observation.m_LandlordSeat;
	if(Seat < 0 || Seat >= 3 || L < 0 || L >= 3 || Seat == L)
		return;

	const int LDown = (L + 1) % 3;
	const int LUp = (L + 2) % 3;
	const int Mate = Seat == LDown ? LUp : LDown;

	if(Observation.m_aRevealed[L] && !Observation.m_aPublicHands[L].empty())
		CardsToArrayNN(Observation.m_aPublicHands[L], pOut + 150);

	int aSeatBid[3] = {-1, -1, -1};
	bool aSeatRobbed[3] = {};
	int RobCount = 0;
	int aPlayedSoFar[15] = {};
	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Type == EActionType::BID && Rec.m_Seat >= 0 && Rec.m_Seat < 3)
			aSeatBid[Rec.m_Seat] = Rec.m_Value;
		else if(Rec.m_Type == EActionType::ROB)
		{
			if(Rec.m_Seat >= 0 && Rec.m_Seat < 3)
				aSeatRobbed[Rec.m_Seat] = true;
			RobCount++;
		}
		else if(Rec.m_Type == EActionType::PLAY)
		{
			for(const CCard &Card : Rec.m_Cards)
			{
				if(Card.m_Rank < RANK_COUNT)
					aPlayedSoFar[Card.m_Rank]++;
			}
		}
	}
	CountsToArrayNN(aPlayedSoFar, pOut + 204);

	pOut[258] = Seat == LDown ? 1.0f : 0.0f;
	pOut[259] = Seat == LUp ? 1.0f : 0.0f;
	pOut[260] = Observation.m_aRevealed[L] ? 1.0f : 0.0f;
	pOut[261] = Observation.m_aDoubled[Mate] ? 1.0f : 0.0f;
	pOut[262] = static_cast<float>(Observation.m_aHandCounts[L]) / 20.0f;
	pOut[263] = static_cast<float>(Observation.m_aHandCounts[Mate]) / 17.0f;
	pOut[264] = static_cast<float>(std::min(5, Observation.m_aPlayCounts[L])) / 5.0f;
	pOut[265] = static_cast<float>(std::min(5, Observation.m_aPlayCounts[Mate])) / 5.0f;
	pOut[266] = static_cast<float>(std::min(4, Observation.m_BombCount)) / 4.0f;

	pOut[267] = Observation.m_RoundOpen ? 1.0f : 0.0f;
	pOut[268] = (!Observation.m_RoundOpen && Observation.m_LastPlaySeat == Mate) ? 1.0f : 0.0f;
	pOut[269] = !Observation.m_RoundOpen ?
		std::min(10.0f, static_cast<float>(Observation.m_LastPlay.m_Cards.size())) / 10.0f :
		0.0f;
	pOut[270] = (!Observation.m_RoundOpen &&
		(Observation.m_LastPlay.m_Combination == COMBO_BOMB ||
			Observation.m_LastPlay.m_Combination == COMBO_ROCKET ||
			Observation.m_LastPlay.m_MainRank >= RANK_TWO)) ?
		1.0f :
		0.0f;

	const int HighestIdx = std::max(1, std::min(3, Observation.m_HighestBid)) - 1;
	pOut[271 + HighestIdx] = 1.0f;
	pOut[274 + std::max(0, std::min(2, RobCount))] = 1.0f;

	pOut[277 + BidBucket5(aSeatBid[L])] = 1.0f;
	pOut[282] = aSeatRobbed[L] ? 1.0f : 0.0f;
	pOut[283 + BidBucket5(aSeatBid[Mate])] = 1.0f;
	pOut[288] = aSeatRobbed[Mate] ? 1.0f : 0.0f;

	const int MaxMult = std::max(1, Observation.m_MaxMultiplier);
	const int Shift = std::min(6, RobCount + std::max(0, Observation.m_BombCount));
	const int RevealFactor = Observation.m_aRevealed[L] ? 2 : 1;
	const int CurMult = std::min(MaxMult, std::max(1, Observation.m_HighestBid) * (1 << Shift) * RevealFactor);
	pOut[289] = static_cast<float>(std::min(64, CurMult)) / 16.0f;
	pOut[290] = SafeLog2Mult(MaxMult);
	pOut[291] = (Observation.m_aRevealed[L] && !Observation.m_aPublicHands[L].empty()) ?
		static_cast<float>(EstimateRemainingPlays(Observation.m_aPublicHands[L])) / 12.0f :
		0.0f;
}

bool CBotNeuralModel::EvaluateBid(const CBotObservation &Observation, float aOutEv[4], float aOutWp[4]) const
{
	if(!HasPhaseModels())
		return false;
	float aFeat[BID_FEATURE_DIM];
	float aRaw[8];
	ExtractBidFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::BID, aFeat, aRaw))
		return false;
	for(int Action = 0; Action < 4; Action++)
	{
		aOutEv[Action] = aRaw[Action * 2 + 0];
		aOutWp[Action] = Sigmoid(aRaw[Action * 2 + 1]);
	}
	return true;
}

bool CBotNeuralModel::EvaluateRob(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const
{
	if(!HasPhaseModels())
		return false;
	float aFeat[ROB_FEATURE_DIM];
	float aRaw[4];
	ExtractRobFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::ROB, aFeat, aRaw))
		return false;
	for(int Action = 0; Action < 2; Action++)
	{
		aOutEv[Action] = aRaw[Action * 2 + 0];
		aOutWp[Action] = Sigmoid(aRaw[Action * 2 + 1]);
	}
	return true;
}

bool CBotNeuralModel::EvaluateReveal(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const
{
	if(!HasPhaseModels())
		return false;
	float aFeat[REVEAL_FEATURE_DIM];
	float aRaw[4];
	ExtractRevealFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::REVEAL, aFeat, aRaw))
		return false;
	for(int Action = 0; Action < 2; Action++)
	{
		aOutEv[Action] = aRaw[Action * 2 + 0];
		aOutWp[Action] = Sigmoid(aRaw[Action * 2 + 1]);
	}
	return true;
}

bool CBotNeuralModel::EvaluateDouble(const CBotObservation &Observation, float aOutEv[2], float aOutWp[2]) const
{
	if(!HasPhaseModels())
		return false;
	float aFeat[DOUBLE_FEATURE_DIM];
	float aRaw[4];
	ExtractDoubleFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::DOUBLE, aFeat, aRaw))
		return false;
	for(int Action = 0; Action < 2; Action++)
	{
		aOutEv[Action] = aRaw[Action * 2 + 0];
		aOutWp[Action] = Sigmoid(aRaw[Action * 2 + 1]);
	}
	return true;
}

bool LoadRoleModel(const uint8_t *pData, size_t PayloadEnd, size_t &Offset, SRoleModel &Role)
{
	if(Offset + 8 > PayloadEnd)
		return false;
	Role.m_StateDim = static_cast<int>(ReadU32(pData, Offset, PayloadEnd));
	const uint32_t BlobLen = ReadU32(pData, Offset, PayloadEnd);
	if(Offset + BlobLen > PayloadEnd)
		return false;
	const size_t BlobStart = Offset;
	const size_t BlobEnd = Offset + BlobLen;

	const int LstmIn = ReadI32(pData, Offset, BlobEnd);
	const int LstmHid = ReadI32(pData, Offset, BlobEnd);
	if(LstmIn != LSTM_IN || LstmHid != LSTM_HID)
		return false;
	std::vector<float> ScaleIh, ScaleHh, BiasIh, BiasHh;
	std::vector<int8_t> QWeightIh, QWeightHh;
	if(!ReadFloats(pData, Offset, BlobEnd, LSTM_GATES, ScaleIh))
		return false;
	if(!ReadInt8s(pData, Offset, BlobEnd, static_cast<size_t>(LSTM_GATES) * LSTM_IN, QWeightIh))
		return false;
	if(!ReadFloats(pData, Offset, BlobEnd, LSTM_GATES, ScaleHh))
		return false;
	if(!ReadInt8s(pData, Offset, BlobEnd, static_cast<size_t>(LSTM_GATES) * LSTM_HID, QWeightHh))
		return false;
	if(!ReadFloats(pData, Offset, BlobEnd, LSTM_GATES, BiasIh))
		return false;
	if(!ReadFloats(pData, Offset, BlobEnd, LSTM_GATES, BiasHh))
		return false;

	Role.m_Lstm.m_WeightIhT.resize(static_cast<size_t>(LSTM_IN) * LSTM_GATES);
	Role.m_Lstm.m_WeightHh.resize(static_cast<size_t>(LSTM_GATES) * LSTM_HID);
	Role.m_Lstm.m_Bias.resize(LSTM_GATES);
	for(int Gate = 0; Gate < LSTM_GATES; Gate++)
	{
		Role.m_Lstm.m_Bias[Gate] = BiasIh[Gate] + BiasHh[Gate];
		const float Sih = ScaleIh[Gate];
		const int8_t *pQih = QWeightIh.data() + static_cast<size_t>(Gate) * LSTM_IN;
		for(int Col = 0; Col < LSTM_IN; Col++)
			Role.m_Lstm.m_WeightIhT[static_cast<size_t>(Col) * LSTM_GATES + Gate] = static_cast<float>(pQih[Col]) * Sih;
		const float Shh = ScaleHh[Gate];
		const int8_t *pQhh = QWeightHh.data() + static_cast<size_t>(Gate) * LSTM_HID;
		float *pWHhRow = Role.m_Lstm.m_WeightHh.data() + static_cast<size_t>(Gate) * LSTM_HID;
		for(int Col = 0; Col < LSTM_HID; Col++)
			pWHhRow[Col] = static_cast<float>(pQhh[Col]) * Shh;
	}

	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_in))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_b1_fc1))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_b1_fc2))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_b2_fc1))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_b2_fc2))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_s_proj))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_a_fc1, true))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_a_fc2))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_a_fc3))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_a_out))
		return false;

	if(Offset != BlobEnd)
		return false;
	Offset = BlobStart + BlobLen;

	// Structural checks
	if(Role.m_StateDim != 379 && Role.m_StateDim != 490)
		return false;
	if(Role.m_s_in.m_OutDim != TRUNK_DIM || Role.m_s_in.m_InDim != LSTM_HID + Role.m_StateDim)
		return false;
	if(Role.m_s_b1_fc1.m_OutDim != TRUNK_DIM || Role.m_s_b1_fc1.m_InDim != TRUNK_DIM)
		return false;
	if(Role.m_s_b1_fc2.m_OutDim != TRUNK_DIM || Role.m_s_b1_fc2.m_InDim != TRUNK_DIM)
		return false;
	if(Role.m_s_b2_fc1.m_OutDim != TRUNK_DIM || Role.m_s_b2_fc1.m_InDim != TRUNK_DIM)
		return false;
	if(Role.m_s_b2_fc2.m_OutDim != TRUNK_DIM || Role.m_s_b2_fc2.m_InDim != TRUNK_DIM)
		return false;
	if(Role.m_s_proj.m_OutDim != ACT_DIM || Role.m_s_proj.m_InDim != TRUNK_DIM)
		return false;
	if(Role.m_a_fc1.m_OutDim != ACT_DIM || Role.m_a_fc1.m_InDim != ACTION_EXT_DIM)
		return false;
	if(Role.m_a_fc2.m_OutDim != ACT_DIM || Role.m_a_fc2.m_InDim != ACT_DIM)
		return false;
	if(Role.m_a_fc3.m_OutDim != ACT_DIM || Role.m_a_fc3.m_InDim != ACT_DIM)
		return false;
	if(Role.m_a_out.m_OutDim != 2 || Role.m_a_out.m_InDim != ACT_DIM)
		return false;
	return true;
}

bool LoadPhaseModel(const uint8_t *pData, size_t PayloadEnd, size_t &Offset, EPhaseHead Head, SPhaseModel &Out)
{
	if(Offset + 12 > PayloadEnd)
		return false;
	const uint32_t InDim = ReadU32(pData, Offset, PayloadEnd);
	const uint32_t OutDim = ReadU32(pData, Offset, PayloadEnd);
	const uint32_t BlobLen = ReadU32(pData, Offset, PayloadEnd);
	if(Offset + BlobLen > PayloadEnd)
		return false;
	if(static_cast<int>(InDim) != ExpectedPhaseInDim(Head) ||
		static_cast<int>(OutDim) != ExpectedPhaseOutDim(Head))
		return false;

	const size_t BlobEnd = Offset + BlobLen;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_fc1))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_b1_fc1))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_b1_fc2))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_fc_out))
		return false;
	if(Offset != BlobEnd)
		return false;

	if(Out.m_fc1.m_OutDim != PHASE_HIDDEN_DIM || Out.m_fc1.m_InDim != static_cast<int>(InDim))
		return false;
	if(Out.m_b1_fc1.m_OutDim != PHASE_HIDDEN_DIM || Out.m_b1_fc1.m_InDim != PHASE_HIDDEN_DIM)
		return false;
	if(Out.m_b1_fc2.m_OutDim != PHASE_HIDDEN_DIM || Out.m_b1_fc2.m_InDim != PHASE_HIDDEN_DIM)
		return false;
	if(Out.m_fc_out.m_OutDim != static_cast<int>(OutDim) || Out.m_fc_out.m_InDim != PHASE_HIDDEN_DIM)
		return false;
	Out.m_InDim = static_cast<int>(InDim);
	Out.m_OutDim = static_cast<int>(OutDim);
	return true;
}

std::shared_ptr<const CBotNeuralModel> LoadExpertModelFromMemory(const uint8_t *pData, size_t Size, std::string *pError)
{
	if(!pData || Size < 24)
	{
		if(pError)
			*pError = "model too small";
		return nullptr;
	}
	if(std::memcmp(pData, "DDZNN01\0", 8) != 0)
	{
		if(pError)
			*pError = "bad magic";
		return nullptr;
	}
	size_t Offset = 8;
	const uint32_t Version = ReadU32(pData, Offset, Size);
	const uint32_t HeaderSize = ReadU32(pData, Offset, Size);
	const uint32_t StoredCrc = ReadU32(pData, Offset, Size);
	if((Version != 1 && Version != 2) || HeaderSize != 20)
	{
		if(pError)
			*pError = "unsupported version";
		return nullptr;
	}
	const uint32_t CalcCrc = ComputeCrc32(pData + HeaderSize, Size - HeaderSize);
	if(CalcCrc != StoredCrc)
	{
		if(pError)
			*pError = "crc mismatch";
		return nullptr;
	}
	Offset = HeaderSize;
	const uint32_t NumRoles = ReadU32(pData, Offset, Size);
	if(NumRoles != 3)
	{
		if(pError)
			*pError = "invalid role count";
		return nullptr;
	}
	auto pModel = std::make_shared<CBotNeuralModel>();
	pModel->m_pImpl->m_Version = static_cast<int>(Version);
	pModel->m_pImpl->m_aRoles.resize(NumRoles);
	for(uint32_t RoleIdx = 0; RoleIdx < NumRoles; RoleIdx++)
	{
		if(!LoadRoleModel(pData, Size, Offset, pModel->m_pImpl->m_aRoles[RoleIdx]))
		{
			if(pError)
				*pError = "corrupt role blob";
			return nullptr;
		}
	}
	const int ExpectedDim[3] = {379, 490, 490};
	for(int R = 0; R < 3; R++)
	{
		if(pModel->StateDim(R) != ExpectedDim[R])
		{
			if(pError)
				*pError = "unexpected state dim";
			return nullptr;
		}
	}
	if(Version == 2)
	{
		if(Offset + 4 > Size)
		{
			if(pError)
				*pError = "truncated phase header";
			return nullptr;
		}
		const uint32_t NumPhases = ReadU32(pData, Offset, Size);
		if(NumPhases != static_cast<uint32_t>(EPhaseHead::COUNT))
		{
			if(pError)
				*pError = "invalid phase head count";
			return nullptr;
		}
		for(uint32_t PhaseIdx = 0; PhaseIdx < NumPhases; PhaseIdx++)
		{
			const EPhaseHead Head = static_cast<EPhaseHead>(PhaseIdx);
			if(!LoadPhaseModel(pData, Size, Offset, Head, pModel->m_pImpl->m_aPhases[PhaseIdx]))
			{
				if(pError)
					*pError = "corrupt phase blob";
				return nullptr;
			}
		}
		pModel->m_pImpl->m_HasPhases = true;
	}
	if(Offset != Size)
	{
		if(pError)
			*pError = "trailing model bytes";
		return nullptr;
	}
	return pModel;
}

std::shared_ptr<const CBotNeuralModel> LoadExpertModelFromFile(const char *pPath, std::string *pError)
{
	if(!pPath || pPath[0] == '\0')
	{
		if(pError)
			*pError = "empty path";
		return nullptr;
	}
	std::ifstream File(pPath, std::ios::binary | std::ios::ate);
	if(!File)
	{
		if(pError)
			*pError = std::string("cannot open ") + pPath;
		return nullptr;
	}
	const std::streamsize Size = File.tellg();
	if(Size <= 0 || Size > 64 * 1024 * 1024)
	{
		if(pError)
			*pError = "invalid file size";
		return nullptr;
	}
	File.seekg(0, std::ios::beg);
	std::vector<uint8_t> Data(static_cast<size_t>(Size));
	if(!File.read(reinterpret_cast<char *>(Data.data()), Size))
	{
		if(pError)
			*pError = "read failed";
		return nullptr;
	}
	return LoadExpertModelFromMemory(Data.data(), Data.size(), pError);
}

namespace
{
std::mutex g_ModelMutex;
std::shared_ptr<const CBotNeuralModel> g_pGlobalModel;
} // namespace

void SetGlobalExpertModel(std::shared_ptr<const CBotNeuralModel> pModel)
{
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	g_pGlobalModel = std::move(pModel);
}

std::shared_ptr<const CBotNeuralModel> GetGlobalExpertModel()
{
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	return g_pGlobalModel;
}

bool HasGlobalExpertModel()
{
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	return g_pGlobalModel != nullptr;
}

} // namespace doudizhu
