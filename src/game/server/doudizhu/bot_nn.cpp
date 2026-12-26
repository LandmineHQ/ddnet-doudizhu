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

// V3 (DDZNN01 v3/v4) structures.
constexpr int V3_CONV_CH = 96;
constexpr int V3_CONV_EMB = 320;
constexpr int V3_LSTM_HID = 256;
constexpr int V3_LSTM_GATES = V3_LSTM_HID * 4;
constexpr int V3_TRUNK_DIM = 640;
constexpr int V3_TRUNK_BLOCKS = 4;
constexpr int V3_BELIEF_HID = 256;
constexpr int V3_ACT_DIM = 256;
constexpr int V3_ACT_BLOCKS = 2;

struct SLayerNorm
{
	int m_Dim = 0;
	std::vector<float> m_Weight;
	std::vector<float> m_Bias;
};

struct SQuantConv1d
{
	int m_OutCh = 0;
	int m_InCh = 0;
	int m_Kernel = 3;
	std::vector<float> m_Weight; // [OutCh * InCh * Kernel]
	std::vector<float> m_Bias;   // [OutCh]
};

struct SConvResBlock
{
	SLayerNorm m_Ln1;
	SQuantConv1d m_Conv1;
	SLayerNorm m_Ln2;
	SQuantConv1d m_Conv2;
};

struct SMlpResBlock
{
	SLayerNorm m_Ln;
	SQuantLinear m_Fc1;
	SQuantLinear m_Fc2;
};

struct SRoleModelV3
{
	SQuantConv1d m_ConvIn;
	SConvResBlock m_ConvB1;
	SConvResBlock m_ConvB2;
	SLayerNorm m_ConvLn;
	SQuantLinear m_ConvProj;
	SLayerNorm m_ConvProjLn;
	SQuantLstm m_Lstm;
	SQuantLinear m_SIn;
	std::vector<SMlpResBlock> m_SBlocks;
	SLayerNorm m_SLn;
	SQuantLinear m_BFc1;
	SQuantLinear m_BOut;
	SQuantLinear m_BBack;
	SLayerNorm m_SFinalLn;
	SQuantLinear m_SBias;
	SQuantLinear m_SScale;
	SQuantLinear m_AIn;
	std::vector<SMlpResBlock> m_ABlocks;
	SLayerNorm m_ALn;
	SQuantLinear m_AOut;
};

struct SPhaseModelV3
{
	int m_InDim = 0;
	int m_OutDim = 0;
	int m_HiddenDim = 0;
	SQuantLinear m_Fc1;
	SMlpResBlock m_B1;
	SMlpResBlock m_B2;
	SLayerNorm m_Ln;
	SQuantLinear m_FcOut;
};

int ExpectedPhaseOutDimV4(EPhaseHead Head)
{
	switch(Head)
	{
	case EPhaseHead::BID: return 12;
	case EPhaseHead::ROB: return 6;
	case EPhaseHead::REVEAL: return 6;
	case EPhaseHead::DOUBLE: return 6;
	default: return 0;
	}
}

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

inline float Silu(float X)
{
	return X / (1.0f + std::exp(-X));
}

inline void ForwardLayerNorm(const SLayerNorm &Ln, const float *pX, float *pOut)
{
	const int Dim = Ln.m_Dim;
	float Mean = 0.0f;
	for(int i = 0; i < Dim; i++)
		Mean += pX[i];
	Mean /= static_cast<float>(Dim);
	float Var = 0.0f;
	for(int i = 0; i < Dim; i++)
	{
		const float D = pX[i] - Mean;
		Var += D * D;
	}
	const float InvStd = 1.0f / std::sqrt(Var / static_cast<float>(Dim) + 1e-5f);
	const float *pW = Ln.m_Weight.data();
	const float *pB = Ln.m_Bias.data();
	for(int i = 0; i < Dim; i++)
		pOut[i] = (pX[i] - Mean) * InvStd * pW[i] + pB[i];
}

// Channel-last LayerNorm over a channel-major [Ch * Len] tensor (normalizing
// across channels at each rank position, matching PyTorch LN(x.transpose(1,2)).transpose(1,2)).
inline void ForwardChannelLN(const SLayerNorm &Ln, const float *pIn, float *pOut, int Len, bool ApplySilu)
{
	const int Ch = Ln.m_Dim;
	const float *pW = Ln.m_Weight.data();
	const float *pB = Ln.m_Bias.data();
	for(int Pos = 0; Pos < Len; Pos++)
	{
		float Mean = 0.0f;
		for(int c = 0; c < Ch; c++)
			Mean += pIn[c * Len + Pos];
		Mean /= static_cast<float>(Ch);
		float Var = 0.0f;
		for(int c = 0; c < Ch; c++)
		{
			const float D = pIn[c * Len + Pos] - Mean;
			Var += D * D;
		}
		const float InvStd = 1.0f / std::sqrt(Var / static_cast<float>(Ch) + 1e-5f);
		for(int c = 0; c < Ch; c++)
		{
			float V = (pIn[c * Len + Pos] - Mean) * InvStd * pW[c] + pB[c];
			pOut[c * Len + Pos] = ApplySilu ? Silu(V) : V;
		}
	}
}

// Conv1d with kernel=3, padding=1 over channel-major [Ch * 15] tensors.
void ForwardConv1dK3P1(const SQuantConv1d &Conv, const float *pIn, float *pOut, int Len)
{
	const int OutCh = Conv.m_OutCh;
	const int InCh = Conv.m_InCh;
	const int RowLen = InCh * 3;
	const float *pWBase = Conv.m_Weight.data();
	const float *pBias = Conv.m_Bias.data();
	float aPatch[V3_CONV_CH * 3]; // max InCh is 96
	for(int Pos = 0; Pos < Len; Pos++)
	{
		for(int c = 0; c < InCh; c++)
		{
			const float *pC = pIn + c * Len;
			aPatch[c * 3 + 0] = Pos > 0 ? pC[Pos - 1] : 0.0f;
			aPatch[c * 3 + 1] = pC[Pos];
			aPatch[c * 3 + 2] = Pos + 1 < Len ? pC[Pos + 1] : 0.0f;
		}
		for(int oc = 0; oc < OutCh; oc++)
			pOut[oc * Len + Pos] = DotFloatRow(pWBase + static_cast<size_t>(oc) * RowLen, aPatch, RowLen) + pBias[oc];
	}
}

void ForwardConvResBlock(const SConvResBlock &Blk, float *pX, float *pTmp1, float *pTmp2)
{
	ForwardChannelLN(Blk.m_Ln1, pX, pTmp1, V3_NUM_RANKS, true);
	ForwardConv1dK3P1(Blk.m_Conv1, pTmp1, pTmp2, V3_NUM_RANKS);
	ForwardChannelLN(Blk.m_Ln2, pTmp2, pTmp1, V3_NUM_RANKS, true);
	ForwardConv1dK3P1(Blk.m_Conv2, pTmp1, pTmp2, V3_NUM_RANKS);
	const int Total = Blk.m_Conv2.m_OutCh * V3_NUM_RANKS;
	for(int i = 0; i < Total; i++)
		pX[i] += pTmp2[i];
}

inline void ForwardLinearSilu(const SQuantLinear &Layer, const float *pX, float *pOut)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
		pOut[Row] = Silu(DotFloatRow(pWBase + static_cast<size_t>(Row) * InDim, pX, InDim) + pBias[Row]);
}

inline void ForwardLinearAdd(const SQuantLinear &Layer, const float *pX, float *pInOut)
{
	const int OutDim = Layer.m_OutDim;
	const int InDim = Layer.m_InDim;
	const float *pWBase = Layer.m_Weight.data();
	const float *pBias = Layer.m_Bias.data();
	for(int Row = 0; Row < OutDim; Row++)
		pInOut[Row] += DotFloatRow(pWBase + static_cast<size_t>(Row) * InDim, pX, InDim) + pBias[Row];
}

void ForwardMlpResBlock(const SMlpResBlock &Blk, float *pX, float *pTmp1, float *pTmp2)
{
	ForwardLayerNorm(Blk.m_Ln, pX, pTmp1);
	ForwardLinearSilu(Blk.m_Fc1, pTmp1, pTmp2);
	ForwardLinearAdd(Blk.m_Fc2, pTmp2, pX);
}

// 4-action tiled Pre-LN SiLU residual block for high throughput in the 256-wide action head.
void ForwardMlpResBlock4(const SMlpResBlock &Blk,
	float *pX0, float *pX1, float *pX2, float *pX3)
{
	const int Dim = Blk.m_Ln.m_Dim;
	float aN[4][V3_ACT_DIM];
	ForwardLayerNorm(Blk.m_Ln, pX0, aN[0]);
	ForwardLayerNorm(Blk.m_Ln, pX1, aN[1]);
	ForwardLayerNorm(Blk.m_Ln, pX2, aN[2]);
	ForwardLayerNorm(Blk.m_Ln, pX3, aN[3]);

	float aH[4][V3_ACT_DIM];
	{
		const float *pWBase = Blk.m_Fc1.m_Weight.data();
		const float *pBias = Blk.m_Fc1.m_Bias.data();
		for(int Row = 0; Row < Dim; Row++)
		{
			const float *pW = pWBase + static_cast<size_t>(Row) * Dim;
			float S0 = pBias[Row], S1 = pBias[Row], S2 = pBias[Row], S3 = pBias[Row];
			for(int Col = 0; Col < Dim; Col++)
			{
				const float W = pW[Col];
				S0 += W * aN[0][Col];
				S1 += W * aN[1][Col];
				S2 += W * aN[2][Col];
				S3 += W * aN[3][Col];
			}
			aH[0][Row] = Silu(S0);
			aH[1][Row] = Silu(S1);
			aH[2][Row] = Silu(S2);
			aH[3][Row] = Silu(S3);
		}
	}
	{
		const float *pWBase = Blk.m_Fc2.m_Weight.data();
		const float *pBias = Blk.m_Fc2.m_Bias.data();
		for(int Row = 0; Row < Dim; Row++)
		{
			const float *pW = pWBase + static_cast<size_t>(Row) * Dim;
			float S0 = pBias[Row], S1 = pBias[Row], S2 = pBias[Row], S3 = pBias[Row];
			for(int Col = 0; Col < Dim; Col++)
			{
				const float W = pW[Col];
				S0 += W * aH[0][Col];
				S1 += W * aH[1][Col];
				S2 += W * aH[2][Col];
				S3 += W * aH[3][Col];
			}
			pX0[Row] += S0;
			pX1[Row] += S1;
			pX2[Row] += S2;
			pX3[Row] += S3;
		}
	}
}

void ForwardSparseActionFiLM(const SQuantLinear &AIn, const float *pAct,
	const float *pSBias, const float *pSScale, float *pOut)
{
	const int OutDim = AIn.m_OutDim;
	const int InDim = AIn.m_InDim;
	std::fill(pOut, pOut + OutDim, 0.0f);
	const float *pWT = AIn.m_WeightT.data();
	for(int Col = 0; Col < InDim; Col++)
	{
		const float X = pAct[Col];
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
		pOut[Row] = Silu(pSBias[Row] + pOut[Row] * pSScale[Row]);
}

void ForwardLSTM256(const SQuantLstm &Lstm, const float *pZ, float *pOutH)
{
	float H[V3_LSTM_HID] = {};
	float C[V3_LSTM_HID] = {};
	float Gates[V3_LSTM_GATES];
	const float *pWIhT = Lstm.m_WeightIhT.data();
	const float *pWHh = Lstm.m_WeightHh.data();
	const float *pBias = Lstm.m_Bias.data();
	for(int Step = 0; Step < V3_HIST_STEPS; Step++)
	{
		const float *pX = pZ + Step * V3_HIST_STEP_DIM;
		std::memcpy(Gates, pBias, sizeof(Gates));
		for(int Col = 0; Col < V3_HIST_STEP_DIM; Col++)
		{
			const float X = pX[Col];
			if(X == 0.0f)
				continue;
			const float *pCol = pWIhT + static_cast<size_t>(Col) * V3_LSTM_GATES;
			if(X == 1.0f)
			{
				for(int Gate = 0; Gate < V3_LSTM_GATES; Gate++)
					Gates[Gate] += pCol[Gate];
			}
			else
			{
				for(int Gate = 0; Gate < V3_LSTM_GATES; Gate++)
					Gates[Gate] += X * pCol[Gate];
			}
		}
		if(Step > 0)
		{
			for(int Gate = 0; Gate < V3_LSTM_GATES; Gate++)
				Gates[Gate] += DotFloatRow(pWHh + static_cast<size_t>(Gate) * V3_LSTM_HID, H, V3_LSTM_HID);
		}
		for(int Unit = 0; Unit < V3_LSTM_HID; Unit++)
		{
			const float I = Sigmoid(Gates[Unit]);
			const float F = Sigmoid(Gates[V3_LSTM_HID + Unit]);
			const float G = std::tanh(Gates[V3_LSTM_HID * 2 + Unit]);
			const float O = Sigmoid(Gates[V3_LSTM_HID * 3 + Unit]);
			C[Unit] = F * C[Unit] + I * G;
			H[Unit] = O * std::tanh(C[Unit]);
		}
	}
	std::memcpy(pOutH, H, sizeof(H));
}

bool ReadLayerNorm(const uint8_t *p, size_t &Offset, size_t Limit, SLayerNorm &Ln)
{
	if(Offset + 4 > Limit)
		return false;
	const int Dim = ReadI32(p, Offset, Limit);
	if(Dim <= 0 || Dim > 4096)
		return false;
	Ln.m_Dim = Dim;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Dim), Ln.m_Weight))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Dim), Ln.m_Bias))
		return false;
	return true;
}

bool ReadConv1d(const uint8_t *p, size_t &Offset, size_t Limit, SQuantConv1d &Conv)
{
	if(Offset + 12 > Limit)
		return false;
	const int OutCh = ReadI32(p, Offset, Limit);
	const int InCh = ReadI32(p, Offset, Limit);
	const int Kernel = ReadI32(p, Offset, Limit);
	if(OutCh <= 0 || InCh <= 0 || Kernel != 3 || OutCh > 1024 || InCh > 1024)
		return false;
	Conv.m_OutCh = OutCh;
	Conv.m_InCh = InCh;
	Conv.m_Kernel = Kernel;
	const size_t RowLen = static_cast<size_t>(InCh) * static_cast<size_t>(Kernel);
	std::vector<float> Scale;
	std::vector<int8_t> QWeight;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(OutCh), Scale))
		return false;
	if(!ReadInt8s(p, Offset, Limit, static_cast<size_t>(OutCh) * RowLen, QWeight))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(OutCh), Conv.m_Bias))
		return false;
	Conv.m_Weight.resize(static_cast<size_t>(OutCh) * RowLen);
	for(int Row = 0; Row < OutCh; Row++)
	{
		const float S = Scale[Row];
		const int8_t *pQ = QWeight.data() + static_cast<size_t>(Row) * RowLen;
		float *pW = Conv.m_Weight.data() + static_cast<size_t>(Row) * RowLen;
		for(size_t Col = 0; Col < RowLen; Col++)
			pW[Col] = static_cast<float>(pQ[Col]) * S;
	}
	return true;
}

bool ReadConvResBlock(const uint8_t *p, size_t &Offset, size_t Limit, SConvResBlock &Blk)
{
	return ReadLayerNorm(p, Offset, Limit, Blk.m_Ln1) &&
		ReadConv1d(p, Offset, Limit, Blk.m_Conv1) &&
		ReadLayerNorm(p, Offset, Limit, Blk.m_Ln2) &&
		ReadConv1d(p, Offset, Limit, Blk.m_Conv2);
}

bool ReadMlpResBlock(const uint8_t *p, size_t &Offset, size_t Limit, SMlpResBlock &Blk)
{
	return ReadLayerNorm(p, Offset, Limit, Blk.m_Ln) &&
		ReadLinear(p, Offset, Limit, Blk.m_Fc1) &&
		ReadLinear(p, Offset, Limit, Blk.m_Fc2);
}

bool ReadLstmGeneric(const uint8_t *p, size_t &Offset, size_t Limit, int ExpectedIn, int ExpectedHid, SQuantLstm &Lstm)
{
	if(Offset + 8 > Limit)
		return false;
	const int LstmIn = ReadI32(p, Offset, Limit);
	const int LstmHid = ReadI32(p, Offset, Limit);
	if(LstmIn != ExpectedIn || LstmHid != ExpectedHid)
		return false;
	const int Gates = LstmHid * 4;
	std::vector<float> ScaleIh, ScaleHh, BiasIh, BiasHh;
	std::vector<int8_t> QWeightIh, QWeightHh;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Gates), ScaleIh))
		return false;
	if(!ReadInt8s(p, Offset, Limit, static_cast<size_t>(Gates) * LstmIn, QWeightIh))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Gates), ScaleHh))
		return false;
	if(!ReadInt8s(p, Offset, Limit, static_cast<size_t>(Gates) * LstmHid, QWeightHh))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Gates), BiasIh))
		return false;
	if(!ReadFloats(p, Offset, Limit, static_cast<size_t>(Gates), BiasHh))
		return false;
	Lstm.m_WeightIhT.resize(static_cast<size_t>(LstmIn) * Gates);
	Lstm.m_WeightHh.resize(static_cast<size_t>(Gates) * LstmHid);
	Lstm.m_Bias.resize(static_cast<size_t>(Gates));
	for(int Gate = 0; Gate < Gates; Gate++)
	{
		Lstm.m_Bias[Gate] = BiasIh[Gate] + BiasHh[Gate];
		const float Sih = ScaleIh[Gate];
		const int8_t *pQih = QWeightIh.data() + static_cast<size_t>(Gate) * LstmIn;
		for(int Col = 0; Col < LstmIn; Col++)
			Lstm.m_WeightIhT[static_cast<size_t>(Col) * Gates + Gate] = static_cast<float>(pQih[Col]) * Sih;
		const float Shh = ScaleHh[Gate];
		const int8_t *pQhh = QWeightHh.data() + static_cast<size_t>(Gate) * LstmHid;
		float *pWHhRow = Lstm.m_WeightHh.data() + static_cast<size_t>(Gate) * LstmHid;
		for(int Col = 0; Col < LstmHid; Col++)
			pWHhRow[Col] = static_cast<float>(pQhh[Col]) * Shh;
	}
	return true;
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
	std::vector<SRoleModelV3> m_aRolesV3;
	bool m_HasPhases = false;
	SPhaseModel m_aPhases[static_cast<int>(EPhaseHead::COUNT)];
	SPhaseModelV3 m_aPhasesV3[static_cast<int>(EPhaseHead::COUNT)];
};

CBotNeuralModel::CBotNeuralModel() : m_pImpl(new SImpl()) {}
CBotNeuralModel::~CBotNeuralModel() = default;

int CBotNeuralModel::FormatVersion() const
{
	return m_pImpl->m_Version;
}

bool CBotNeuralModel::IsV3() const
{
	return m_pImpl->m_Version >= 3;
}

int CBotNeuralModel::NumRoles() const
{
	return m_pImpl->m_Version >= 3 ? static_cast<int>(m_pImpl->m_aRolesV3.size()) : static_cast<int>(m_pImpl->m_aRoles.size());
}

int CBotNeuralModel::StateDim(int Role) const
{
	if(Role < 0 || Role >= NumRoles())
		return 0;
	if(m_pImpl->m_Version >= 3)
		return V3_CTX_DIM;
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
	return m_pImpl->m_Version >= 4 ? m_pImpl->m_aPhasesV3[Idx].m_InDim : m_pImpl->m_aPhases[Idx].m_InDim;
}

int CBotNeuralModel::PhaseOutDim(EPhaseHead Head) const
{
	const int Idx = static_cast<int>(Head);
	if(!m_pImpl->m_HasPhases || Idx < 0 || Idx >= static_cast<int>(EPhaseHead::COUNT))
		return 0;
	return m_pImpl->m_Version >= 4 ? m_pImpl->m_aPhasesV3[Idx].m_OutDim : m_pImpl->m_aPhases[Idx].m_OutDim;
}

bool CBotNeuralModel::EvaluatePhaseRaw(EPhaseHead Head, const float *pFeatures, float *pOutValues) const
{
	const int Idx = static_cast<int>(Head);
	if(!m_pImpl->m_HasPhases || Idx < 0 || Idx >= static_cast<int>(EPhaseHead::COUNT) || !pFeatures || !pOutValues)
		return false;
	if(m_pImpl->m_Version >= 4)
	{
		const SPhaseModelV3 &M = m_pImpl->m_aPhasesV3[Idx];
		if(M.m_InDim <= 0 || M.m_OutDim <= 0 || M.m_HiddenDim != V3_PHASE_HIDDEN_DIM)
			return false;
		float H[V3_PHASE_HIDDEN_DIM];
		float Tmp1[V3_PHASE_HIDDEN_DIM];
		float Tmp2[V3_PHASE_HIDDEN_DIM];
		ForwardLinear(M.m_Fc1, pFeatures, H);
		ForwardMlpResBlock(M.m_B1, H, Tmp1, Tmp2);
		ForwardMlpResBlock(M.m_B2, H, Tmp1, Tmp2);
		ForwardLayerNorm(M.m_Ln, H, Tmp1);
		ForwardLinear(M.m_FcOut, Tmp1, pOutValues);
		return true;
	}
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

bool CBotNeuralModel::EvaluateRawV3(int Role, const float *pCards, const float *pZ, const float *pCtx,
	const float *pBeliefMask, const float *pBeliefKnown,
	const float *pActionsV3, int NumActions, float *pOutQ, float *pOutBelief108) const
{
	if(m_pImpl->m_Version < 3 || Role < 0 || Role >= NumRoles() || NumActions <= 0 ||
		!pCards || !pZ || !pCtx || !pBeliefMask || !pBeliefKnown || !pActionsV3 || !pOutQ)
		return false;
	const SRoleModelV3 &M = m_pImpl->m_aRolesV3[Role];

	// 1. Card-matrix 1D-Conv encoder over 15 ranks.
	float C[V3_CONV_CH * V3_NUM_RANKS];
	float CTmp1[V3_CONV_CH * V3_NUM_RANKS];
	float CTmp2[V3_CONV_CH * V3_NUM_RANKS];
	ForwardConv1dK3P1(M.m_ConvIn, pCards, C, V3_NUM_RANKS);
	ForwardConvResBlock(M.m_ConvB1, C, CTmp1, CTmp2);
	ForwardConvResBlock(M.m_ConvB2, C, CTmp1, CTmp2);
	ForwardChannelLN(M.m_ConvLn, C, CTmp1, V3_NUM_RANKS, true);
	float CEmbRaw[V3_CONV_EMB];
	float CEmb[V3_CONV_EMB];
	ForwardLinear(M.m_ConvProj, CTmp1, CEmbRaw);
	ForwardLayerNorm(M.m_ConvProjLn, CEmbRaw, CEmb);
	for(int i = 0; i < V3_CONV_EMB; i++)
		CEmb[i] = Silu(CEmb[i]);

	// 2. History LSTM-256 encoder.
	float H[V3_LSTM_HID];
	ForwardLSTM256(M.m_Lstm, pZ, H);

	// 3. Residual State Trunk (4 x 640 Pre-LN SiLU).
	float TrunkIn[V3_CONV_EMB + V3_LSTM_HID + V3_CTX_DIM];
	std::memcpy(TrunkIn, CEmb, sizeof(CEmb));
	std::memcpy(TrunkIn + V3_CONV_EMB, H, sizeof(H));
	std::memcpy(TrunkIn + V3_CONV_EMB + V3_LSTM_HID, pCtx, sizeof(float) * V3_CTX_DIM);

	float S[V3_TRUNK_DIM];
	float STmp1[V3_TRUNK_DIM];
	float STmp2[V3_TRUNK_DIM];
	ForwardLinear(M.m_SIn, TrunkIn, S);
	for(const SMlpResBlock &Blk : M.m_SBlocks)
		ForwardMlpResBlock(Blk, S, STmp1, STmp2);
	ForwardLayerNorm(M.m_SLn, S, STmp1); // STmp1 = s_ln

	// 4. DouZero+ Public-Masked Opponent Belief Head + State Enrichment.
	float BHid[V3_BELIEF_HID];
	float BLogits[V3_BELIEF_DIM];
	float BProbs[V3_BELIEF_DIM];
	ForwardLinearSilu(M.m_BFc1, STmp1, BHid);
	ForwardLinear(M.m_BOut, BHid, BLogits);
	for(int i = 0; i < V3_BELIEF_DIM; i++)
		BProbs[i] = pBeliefMask[i] * pBeliefKnown[i] + (1.0f - pBeliefMask[i]) * Sigmoid(BLogits[i]);
	if(pOutBelief108)
		std::memcpy(pOutBelief108, BProbs, sizeof(BProbs));

	std::memcpy(S, STmp1, sizeof(S));
	ForwardLinearAdd(M.m_BBack, BProbs, S);
	ForwardLayerNorm(M.m_SFinalLn, S, STmp2); // STmp2 = s_enriched

	// 5. FiLM State-to-Action Conditioning.
	float SBias[V3_ACT_DIM];
	float SScale[V3_ACT_DIM];
	ForwardLinear(M.m_SBias, STmp2, SBias);
	ForwardLinear(M.m_SScale, STmp2, SScale);
	for(int i = 0; i < V3_ACT_DIM; i++)
		SScale[i] = 1.0f + 0.5f * std::tanh(SScale[i]);

	// 6. Per-Action Residual Head (4-action tiled GEMM).
	int Act = 0;
	for(; Act + 4 <= NumActions; Act += 4)
	{
		float A[4][V3_ACT_DIM];
		for(int b = 0; b < 4; b++)
		{
			const float *pAct = pActionsV3 + static_cast<size_t>(Act + b) * V3_ACTION_DIM;
			ForwardSparseActionFiLM(M.m_AIn, pAct, SBias, SScale, A[b]);
		}
		for(const SMlpResBlock &Blk : M.m_ABlocks)
			ForwardMlpResBlock4(Blk, A[0], A[1], A[2], A[3]);
		for(int b = 0; b < 4; b++)
		{
			float ANorm[V3_ACT_DIM];
			ForwardLayerNorm(M.m_ALn, A[b], ANorm);
			ForwardLinear(M.m_AOut, ANorm, pOutQ + static_cast<size_t>(Act + b) * 3);
		}
	}
	for(; Act < NumActions; Act++)
	{
		const float *pAct = pActionsV3 + static_cast<size_t>(Act) * V3_ACTION_DIM;
		float A[V3_ACT_DIM];
		float ATmp1[V3_ACT_DIM];
		float ATmp2[V3_ACT_DIM];
		ForwardSparseActionFiLM(M.m_AIn, pAct, SBias, SScale, A);
		for(const SMlpResBlock &Blk : M.m_ABlocks)
			ForwardMlpResBlock(Blk, A, ATmp1, ATmp2);
		ForwardLayerNorm(M.m_ALn, A, ATmp1);
		ForwardLinear(M.m_AOut, ATmp1, pOutQ + static_cast<size_t>(Act) * 3);
	}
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

namespace
{
int EstimatePlaysFromCountsNN(const int *pSource)
{
	int Counts[15];
	for(int Rank = 0; Rank < 15; Rank++)
		Counts[Rank] = pSource[Rank];
	int Plays = 0;
	if(Counts[RANK_BLACK_JOKER] > 0 && Counts[RANK_RED_JOKER] > 0)
	{
		Plays++;
		Counts[RANK_BLACK_JOKER] = 0;
		Counts[RANK_RED_JOKER] = 0;
	}
	for(int Rank = 0; Rank < 13; Rank++)
	{
		if(Counts[Rank] == 4)
		{
			Plays++;
			Counts[Rank] = 0;
		}
	}
	for(int Start = 0; Start < 12;)
	{
		if(Counts[Start] < 3)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && Counts[End + 1] >= 3)
			End++;
		if(End - Start + 1 >= 2)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 3;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(Counts[Start] < 2)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && Counts[End + 1] >= 2)
			End++;
		if(End - Start + 1 >= 3)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 2;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(Counts[Start] < 1)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && Counts[End + 1] >= 1)
			End++;
		if(End - Start + 1 >= 5)
		{
			Plays++;
			for(int Rank = Start; Rank <= End; Rank++)
				Counts[Rank] -= 1;
		}
		Start = End + 1;
	}
	int Trios = 0;
	int Pairs = 0;
	int Singles = 0;
	for(int Rank = 0; Rank < 15; Rank++)
	{
		if(Counts[Rank] >= 3)
			Trios++;
		else if(Counts[Rank] == 2)
			Pairs++;
		else if(Counts[Rank] == 1)
			Singles++;
	}
	const int PairsAbsorbed = std::min(Trios, Pairs);
	Pairs -= PairsAbsorbed;
	const int SinglesAbsorbed = std::min(Trios - PairsAbsorbed, Singles);
	Singles -= SinglesAbsorbed;
	Plays += Trios + Pairs + Singles;
	return std::max(Plays, 0);
}

void WriteCardPlane4(float *pCards, int BaseCh, const int *pCounts)
{
	for(int Rank = 0; Rank < 13; Rank++)
	{
		const int C = std::max(0, std::min(4, pCounts[Rank]));
		for(int K = 0; K < 4; K++)
			pCards[(BaseCh + K) * V3_NUM_RANKS + Rank] = K < C ? 1.0f : 0.0f;
	}
	pCards[(BaseCh + 0) * V3_NUM_RANKS + RANK_BLACK_JOKER] = pCounts[RANK_BLACK_JOKER] > 0 ? 1.0f : 0.0f;
	pCards[(BaseCh + 0) * V3_NUM_RANKS + RANK_RED_JOKER] = pCounts[RANK_RED_JOKER] > 0 ? 1.0f : 0.0f;
}

void WriteHandStructPlanes(float *pCards, int BaseCh, const int *pCounts)
{
	for(int Start = 0; Start < 12;)
	{
		if(pCounts[Start] < 1)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && pCounts[End + 1] >= 1)
			End++;
		if(End - Start + 1 >= 5)
		{
			for(int R = Start; R <= End; R++)
				pCards[(BaseCh + 0) * V3_NUM_RANKS + R] = 1.0f;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(pCounts[Start] < 2)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && pCounts[End + 1] >= 2)
			End++;
		if(End - Start + 1 >= 3)
		{
			for(int R = Start; R <= End; R++)
				pCards[(BaseCh + 1) * V3_NUM_RANKS + R] = 1.0f;
		}
		Start = End + 1;
	}
	for(int Start = 0; Start < 12;)
	{
		if(pCounts[Start] < 3)
		{
			Start++;
			continue;
		}
		int End = Start;
		while(End + 1 < 12 && pCounts[End + 1] >= 3)
			End++;
		if(End - Start + 1 >= 2)
		{
			for(int R = Start; R <= End; R++)
				pCards[(BaseCh + 2) * V3_NUM_RANKS + R] = 1.0f;
		}
		Start = End + 1;
	}
	for(int Rank = 0; Rank < 13; Rank++)
	{
		if(pCounts[Rank] == 4)
			pCards[(BaseCh + 3) * V3_NUM_RANKS + Rank] = 1.0f;
	}
	if(pCounts[RANK_BLACK_JOKER] > 0 && pCounts[RANK_RED_JOKER] > 0)
	{
		pCards[(BaseCh + 3) * V3_NUM_RANKS + RANK_BLACK_JOKER] = 1.0f;
		pCards[(BaseCh + 3) * V3_NUM_RANKS + RANK_RED_JOKER] = 1.0f;
	}
}

void WriteBeliefBoundsSlot(int Rank, int MinCount, int MaxCount, float *pMask54, float *pKnown54)
{
	if(Rank < 13)
	{
		for(int K = 0; K < 4; K++)
		{
			const int Idx = Rank * 4 + K;
			if(K < MinCount)
			{
				pMask54[Idx] = 1.0f;
				pKnown54[Idx] = 1.0f;
			}
			else if(K >= MaxCount)
			{
				pMask54[Idx] = 1.0f;
				pKnown54[Idx] = 0.0f;
			}
			else
			{
				pMask54[Idx] = 0.0f;
				pKnown54[Idx] = 0.0f;
			}
		}
	}
	else
	{
		const int Idx = Rank == RANK_BLACK_JOKER ? 52 : 53;
		if(MinCount >= 1)
		{
			pMask54[Idx] = 1.0f;
			pKnown54[Idx] = 1.0f;
		}
		else if(MaxCount <= 0)
		{
			pMask54[Idx] = 1.0f;
			pKnown54[Idx] = 0.0f;
		}
		else
		{
			pMask54[Idx] = 0.0f;
			pKnown54[Idx] = 0.0f;
		}
	}
}
} // namespace

void ExtractV3State(const CBotObservation &Observation, float *pCards, float *pZ, float *pCtx,
	float *pBeliefMask, float *pBeliefKnown, int *pRoleOut)
{
	const int SeatCount = Observation.m_SeatCount > 0 ? Observation.m_SeatCount : 3;
	const int Seat = std::max(0, std::min(2, Observation.m_Seat));
	const int L = Observation.m_LandlordSeat >= 0 && Observation.m_LandlordSeat < 3 ? Observation.m_LandlordSeat : 0;
	const int Role = DouZeroRoleNN(Seat, L, SeatCount);
	if(pRoleOut)
		*pRoleOut = Role;

	const int LDown = DouZeroSeatOfRoleNN(1, L, SeatCount);
	const int LUp = DouZeroSeatOfRoleNN(2, L, SeatCount);
	const int Other1 = Role == 0 ? LDown : L;
	const int Other2 = Role == 0 ? LUp : (Role == 1 ? LUp : LDown);

	if(pZ)
		FillZNN(Observation, pZ);
	if(pCards)
		std::fill(pCards, pCards + V3_CARD_MATRIX_DIM, 0.0f);
	if(pCtx)
		std::fill(pCtx, pCtx + V3_CTX_DIM, 0.0f);
	if(pBeliefMask)
		std::fill(pBeliefMask, pBeliefMask + V3_BELIEF_DIM, 0.0f);
	if(pBeliefKnown)
		std::fill(pBeliefKnown, pBeliefKnown + V3_BELIEF_DIM, 0.0f);

	int aPlayedCounts[3][15] = {};
	int aLastMoveCounts[3][15] = {};
	int aTotalPlayed[15] = {};
	int aSeatBid[3] = {-1, -1, -1};
	bool aSeatRobbed[3] = {};
	int RobCount = 0;

	// Track public pass clues vs opponents.
	int aPassSingle[3] = {};
	int aPassPair[3] = {};
	int aPassTrio[3] = {};
	int aPassStraight[3] = {};
	int aPassPairStraight[3] = {};
	int aPassAirplane[3] = {};
	int aPassTotalVsOpp[3] = {};
	int aMinSinglePassed[3] = {15, 15, 15};
	int aMinPairPassed[3] = {15, 15, 15};

	ECombination TrickCombo = COMBO_INVALID;
	int TrickMainRank = -1;
	int TrickSeat = -1;
	int ConsecPass = 0;

	for(const CActionRecord &Rec : Observation.m_aHistory)
	{
		if(Rec.m_Seat < 0 || Rec.m_Seat >= 3)
			continue;
		if(Rec.m_Type == EActionType::BID)
		{
			aSeatBid[Rec.m_Seat] = Rec.m_Value;
		}
		else if(Rec.m_Type == EActionType::ROB)
		{
			aSeatRobbed[Rec.m_Seat] = true;
			RobCount++;
		}
		else if(Rec.m_Type == EActionType::PLAY)
		{
			for(int R = 0; R < 15; R++)
				aLastMoveCounts[Rec.m_Seat][R] = 0;
			for(const CCard &Card : Rec.m_Cards)
			{
				if(Card.m_Rank < RANK_COUNT)
				{
					aPlayedCounts[Rec.m_Seat][Card.m_Rank]++;
					aTotalPlayed[Card.m_Rank]++;
					aLastMoveCounts[Rec.m_Seat][Card.m_Rank]++;
				}
			}
			const CPlay Eval = EvaluatePlay(Rec.m_Cards);
			TrickCombo = Eval.m_Combination;
			TrickMainRank = Eval.m_MainRank;
			TrickSeat = Rec.m_Seat;
			ConsecPass = 0;
		}
		else if(Rec.m_Type == EActionType::PASS)
		{
			for(int R = 0; R < 15; R++)
				aLastMoveCounts[Rec.m_Seat][R] = 0;
			if(TrickCombo != COMBO_INVALID && TrickSeat >= 0 && TrickSeat != Rec.m_Seat &&
				!IsTeammateNN(TrickSeat, Rec.m_Seat, L))
			{
				aPassTotalVsOpp[Rec.m_Seat]++;
				if(TrickCombo == COMBO_SINGLE)
				{
					aPassSingle[Rec.m_Seat]++;
					if(TrickMainRank >= 0 && TrickMainRank < aMinSinglePassed[Rec.m_Seat])
						aMinSinglePassed[Rec.m_Seat] = TrickMainRank;
				}
				else if(TrickCombo == COMBO_PAIR)
				{
					aPassPair[Rec.m_Seat]++;
					if(TrickMainRank >= 0 && TrickMainRank < aMinPairPassed[Rec.m_Seat])
						aMinPairPassed[Rec.m_Seat] = TrickMainRank;
				}
				else if(TrickCombo == COMBO_TRIO || TrickCombo == COMBO_TRIO_SINGLE || TrickCombo == COMBO_TRIO_PAIR)
					aPassTrio[Rec.m_Seat]++;
				else if(TrickCombo == COMBO_STRAIGHT)
					aPassStraight[Rec.m_Seat]++;
				else if(TrickCombo == COMBO_PAIR_STRAIGHT)
					aPassPairStraight[Rec.m_Seat]++;
				else if(TrickCombo == COMBO_AIRPLANE || TrickCombo == COMBO_AIRPLANE_SINGLE || TrickCombo == COMBO_AIRPLANE_PAIR)
					aPassAirplane[Rec.m_Seat]++;
			}
			ConsecPass++;
			if(ConsecPass >= SeatCount - 1)
			{
				TrickCombo = COMBO_INVALID;
				TrickMainRank = -1;
				TrickSeat = -1;
				ConsecPass = 0;
			}
		}
	}

	int aMyCounts[15] = {};
	for(const CCard &Card : Observation.m_Hand)
	{
		if(Card.m_Rank < RANK_COUNT)
			aMyCounts[Card.m_Rank]++;
	}
	int aUnseenCounts[15] = {};
	for(int R = 0; R < 15; R++)
	{
		const int DeckC = R < 13 ? 4 : 1;
		aUnseenCounts[R] = std::max(0, DeckC - aMyCounts[R] - aTotalPlayed[R]);
	}
	int aLastActionCounts[15] = {};
	if(!Observation.m_RoundOpen)
	{
		for(const CCard &Card : Observation.m_LastPlay.m_Cards)
		{
			if(Card.m_Rank < RANK_COUNT)
				aLastActionCounts[Card.m_Rank]++;
		}
	}

	// Unplayed public bottom cards (known to belong to Landlord).
	int aBottomRemCounts[15] = {};
	if(Observation.m_BottomPublic && !Observation.m_BottomCards.empty())
	{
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
			if(!Played && Card.m_Rank < RANK_COUNT)
				aBottomRemCounts[Card.m_Rank]++;
		}
	}

	int aKnownLandlordCounts[15] = {};
	const bool LandlordPublic = Observation.m_aRevealed[L] && !Observation.m_aPublicHands[L].empty();
	if(Role != 0 && LandlordPublic)
	{
		for(const CCard &Card : Observation.m_aPublicHands[L])
		{
			if(Card.m_Rank < RANK_COUNT)
				aKnownLandlordCounts[Card.m_Rank]++;
		}
	}
	else if(Observation.m_BottomPublic)
	{
		for(int R = 0; R < 15; R++)
			aKnownLandlordCounts[R] = aBottomRemCounts[R];
	}

	if(pCards)
	{
		WriteCardPlane4(pCards, 0, aMyCounts);
		WriteCardPlane4(pCards, 4, aUnseenCounts);
		WriteCardPlane4(pCards, 8, aLastActionCounts);
		WriteCardPlane4(pCards, 12, aPlayedCounts[Other1]);
		WriteCardPlane4(pCards, 16, aPlayedCounts[Other2]);
		WriteCardPlane4(pCards, 20, aLastMoveCounts[Other1]);
		WriteCardPlane4(pCards, 24, aLastMoveCounts[Other2]);
		WriteCardPlane4(pCards, 28, aKnownLandlordCounts);
		WriteHandStructPlanes(pCards, 32, aMyCounts);
	}

	if(pBeliefMask && pBeliefKnown)
	{
		const bool Other1Pub = Observation.m_aRevealed[Other1] && !Observation.m_aPublicHands[Other1].empty();
		const bool Other2Pub = Observation.m_aRevealed[Other2] && !Observation.m_aPublicHands[Other2].empty();
		if(Other1Pub || Other2Pub)
		{
			int aC1[15] = {};
			int aC2[15] = {};
			if(Other1Pub)
			{
				for(const CCard &Card : Observation.m_aPublicHands[Other1])
					if(Card.m_Rank < RANK_COUNT)
						aC1[Card.m_Rank]++;
				if(Other2Pub)
				{
					for(const CCard &Card : Observation.m_aPublicHands[Other2])
						if(Card.m_Rank < RANK_COUNT)
							aC2[Card.m_Rank]++;
				}
				else
				{
					for(int R = 0; R < 15; R++)
						aC2[R] = std::max(0, aUnseenCounts[R] - aC1[R]);
				}
			}
			else
			{
				for(const CCard &Card : Observation.m_aPublicHands[Other2])
					if(Card.m_Rank < RANK_COUNT)
						aC2[Card.m_Rank]++;
				for(int R = 0; R < 15; R++)
					aC1[R] = std::max(0, aUnseenCounts[R] - aC2[R]);
			}
			for(int Idx = 0; Idx < V3_BELIEF_DIM; Idx++)
				pBeliefMask[Idx] = 1.0f;
			CountsToArrayNN(aC1, pBeliefKnown);
			CountsToArrayNN(aC2, pBeliefKnown + 54);
		}
		else
		{
			const int H1 = std::max(0, Observation.m_aHandCounts[Other1]);
			const int H2 = std::max(0, Observation.m_aHandCounts[Other2]);
			for(int R = 0; R < 15; R++)
			{
				const int U = aUnseenCounts[R];
				int Min1 = (Other1 == L && Observation.m_BottomPublic) ? std::min(U, aBottomRemCounts[R]) : 0;
				int Min2 = (Other2 == L && Observation.m_BottomPublic) ? std::min(U, aBottomRemCounts[R]) : 0;
				int Max1 = std::min(U - Min2, H1);
				int Max2 = std::min(U - Min1, H2);
				if(H1 == 0)
				{
					Min1 = Max1 = 0;
					Min2 = Max2 = U;
				}
				else if(H2 == 0)
				{
					Min2 = Max2 = 0;
					Min1 = Max1 = U;
				}
				WriteBeliefBoundsSlot(R, Min1, Max1, pBeliefMask, pBeliefKnown);
				WriteBeliefBoundsSlot(R, Min2, Max2, pBeliefMask + 54, pBeliefKnown + 54);
			}
		}
	}

	if(pCtx)
	{
		auto SetOneHot = [&](int Offset, int Count, int MaxVal) {
			if(Count >= 1)
			{
				const int Clamped = std::max(1, std::min(MaxVal, Count));
				pCtx[Offset + Clamped - 1] = 1.0f;
			}
		};
		SetOneHot(0, Observation.m_aHandCounts[Other1], 20);
		SetOneHot(20, Observation.m_aHandCounts[Other2], 17);
		SetOneHot(37, static_cast<int>(Observation.m_Hand.size()), 20);
		const int Bombs = std::max(0, std::min(14, Observation.m_BombCount));
		pCtx[57 + Bombs] = 1.0f;

		auto BidB5 = [](int V) { return V < 0 ? 0 : std::min(4, V + 1); };
		pCtx[72 + BidB5(aSeatBid[Seat])] = 1.0f;
		pCtx[77 + BidB5(aSeatBid[Other1])] = 1.0f;
		pCtx[82 + BidB5(aSeatBid[Other2])] = 1.0f;

		pCtx[87] = aSeatRobbed[Seat] ? 1.0f : 0.0f;
		pCtx[88] = aSeatRobbed[Other1] ? 1.0f : 0.0f;
		pCtx[89] = aSeatRobbed[Other2] ? 1.0f : 0.0f;

		pCtx[90] = Observation.m_aDoubled[Seat] ? 1.0f : 0.0f;
		pCtx[91] = Observation.m_aDoubled[Other1] ? 1.0f : 0.0f;
		pCtx[92] = Observation.m_aDoubled[Other2] ? 1.0f : 0.0f;

		pCtx[93] = Observation.m_aRevealed[Seat] ? 1.0f : 0.0f;
		pCtx[94] = Observation.m_aRevealed[Other1] ? 1.0f : 0.0f;
		pCtx[95] = Observation.m_aRevealed[Other2] ? 1.0f : 0.0f;

		if(Observation.m_HighestBid >= 1 && Observation.m_HighestBid <= 3)
			pCtx[96 + Observation.m_HighestBid - 1] = 1.0f;
		pCtx[99 + std::max(0, std::min(2, RobCount))] = 1.0f;

		pCtx[102] = Observation.m_RoundOpen ? 1.0f : 0.0f;
		pCtx[103] = (!Observation.m_RoundOpen && Observation.m_LastPlaySeat == Other1) ? 1.0f : 0.0f;
		pCtx[104] = (!Observation.m_RoundOpen && Observation.m_LastPlaySeat == Other2) ? 1.0f : 0.0f;

		if(!Observation.m_RoundOpen && Observation.m_LastPlay.IsValid())
		{
			const int Combo = static_cast<int>(Observation.m_LastPlay.m_Combination);
			if(Combo >= 0 && Combo < 15)
				pCtx[105 + Combo] = 1.0f;
			if(Observation.m_LastPlay.m_MainRank >= 0 && Observation.m_LastPlay.m_MainRank < 15)
				pCtx[120 + Observation.m_LastPlay.m_MainRank] = 1.0f;
			pCtx[135] = static_cast<float>(Observation.m_LastPlay.m_SequenceLength) / 12.0f;
		}

		const int MaxMult = std::max(1, Observation.m_MaxMultiplier);
		const int Shift = std::min(8, RobCount + std::max(0, Observation.m_BombCount));
		const int RevF = Observation.m_aRevealed[L] ? 2 : 1;
		const int CurMult = std::min(MaxMult, std::max(1, Observation.m_HighestBid) * (1 << Shift) * RevF);
		pCtx[136] = std::log2(static_cast<float>(std::max(1, CurMult))) / 6.0f;
		pCtx[137] = static_cast<float>(EstimatePlaysFromCountsNN(aMyCounts)) / 12.0f;
		pCtx[138] = (Observation.m_aPlayCounts[LDown] == 0 && Observation.m_aPlayCounts[LUp] == 0) ? 1.0f : 0.0f;
		pCtx[139] = (Observation.m_aPlayCounts[L] <= 1) ? 1.0f : 0.0f;

		auto WritePassClues = [&](int Offset, int TargetSeat) {
			pCtx[Offset + 0] = std::min(5.0f, static_cast<float>(aPassSingle[TargetSeat])) / 5.0f;
			pCtx[Offset + 1] = aMinSinglePassed[TargetSeat] < 15 ? static_cast<float>(aMinSinglePassed[TargetSeat] + 1) / 15.0f : 0.0f;
			pCtx[Offset + 2] = std::min(5.0f, static_cast<float>(aPassPair[TargetSeat])) / 5.0f;
			pCtx[Offset + 3] = aMinPairPassed[TargetSeat] < 15 ? static_cast<float>(aMinPairPassed[TargetSeat] + 1) / 15.0f : 0.0f;
			pCtx[Offset + 4] = std::min(3.0f, static_cast<float>(aPassTrio[TargetSeat])) / 3.0f;
			pCtx[Offset + 5] = std::min(3.0f, static_cast<float>(aPassStraight[TargetSeat])) / 3.0f;
			pCtx[Offset + 6] = std::min(3.0f, static_cast<float>(aPassPairStraight[TargetSeat])) / 3.0f;
			pCtx[Offset + 7] = std::min(2.0f, static_cast<float>(aPassAirplane[TargetSeat])) / 2.0f;
			pCtx[Offset + 8] = std::min(10.0f, static_cast<float>(aPassTotalVsOpp[TargetSeat])) / 10.0f;
			pCtx[Offset + 9] = std::min(10.0f, static_cast<float>(Observation.m_aPlayCounts[TargetSeat])) / 10.0f;
		};
		WritePassClues(140, Other1);
		WritePassClues(150, Other2);
	}
}

void ExtractV3Action(const CBotObservation &Observation, const CPlay &Play, bool Pass,
	const int *pHandCounts, int HandEstPlays, const int *pUnseenCounts, float *pActionOut)
{
	std::fill(pActionOut, pActionOut + V3_ACTION_DIM, 0.0f);

	int aLocalHand[15] = {};
	const int *pHand = pHandCounts;
	if(!pHand)
	{
		for(const CCard &Card : Observation.m_Hand)
			if(Card.m_Rank < RANK_COUNT)
				aLocalHand[Card.m_Rank]++;
		pHand = aLocalHand;
	}
	int LocalBeforePlays = HandEstPlays;
	if(LocalBeforePlays < 0)
		LocalBeforePlays = EstimatePlaysFromCountsNN(pHand);

	int aLocalUnseen[15] = {};
	const int *pUnseen = pUnseenCounts;
	if(!pUnseen)
	{
		int aPlayed[15] = {};
		for(const CActionRecord &Rec : Observation.m_aHistory)
		{
			if(Rec.m_Type != EActionType::PLAY)
				continue;
			for(const CCard &Card : Rec.m_Cards)
				if(Card.m_Rank < RANK_COUNT)
					aPlayed[Card.m_Rank]++;
		}
		for(int R = 0; R < 15; R++)
			aLocalUnseen[R] = std::max(0, (R < 13 ? 4 : 1) - pHand[R] - aPlayed[R]);
		pUnseen = aLocalUnseen;
	}

	int aRemove[15] = {};
	int CardsPlayed = 0;
	if(!Pass)
	{
		for(const CCard &Card : Play.m_Cards)
		{
			if(Card.m_Rank < RANK_COUNT)
			{
				aRemove[Card.m_Rank]++;
				CardsPlayed++;
			}
		}
		CountsToArrayNN(aRemove, pActionOut);
	}

	int aAfter[15];
	int AfterTotal = 0;
	for(int R = 0; R < 15; R++)
	{
		aAfter[R] = std::max(0, pHand[R] - aRemove[R]);
		AfterTotal += aAfter[R];
	}
	CountsToArrayNN(aAfter, pActionOut + 54);

	if(Pass)
		pActionOut[108] = 1.0f;
	else if(Play.m_Combination <= 14)
		pActionOut[108 + static_cast<int>(Play.m_Combination)] = 1.0f;
	pActionOut[123] = (!Pass && AfterTotal == 0) ? 1.0f : 0.0f;

	if(!Pass && Play.m_MainRank >= 0 && Play.m_MainRank < 15)
		pActionOut[124 + Play.m_MainRank] = 1.0f;
	pActionOut[139] = static_cast<float>(CardsPlayed) / 20.0f;
	pActionOut[140] = (!Pass) ? static_cast<float>(Play.m_SequenceLength) / 12.0f : 0.0f;

	const int AfterPlays = Pass ? LocalBeforePlays : EstimatePlaysFromCountsNN(aAfter);
	pActionOut[141] = static_cast<float>(AfterPlays) / 12.0f;
	pActionOut[142] = static_cast<float>(LocalBeforePlays - AfterPlays) / 4.0f;

	int Singles = 0, Pairs = 0, Trios = 0, Bombs = 0, LowSingles = 0;
	for(int R = 0; R < 15; R++)
	{
		if(aAfter[R] == 1)
		{
			Singles++;
			if(R <= 7)
				LowSingles++;
		}
		else if(aAfter[R] == 2)
			Pairs++;
		else if(aAfter[R] == 3)
			Trios++;
		else if(aAfter[R] == 4)
			Bombs++;
	}
	const bool AfterRocket = aAfter[RANK_BLACK_JOKER] > 0 && aAfter[RANK_RED_JOKER] > 0;
	const int AfterControl = aAfter[RANK_ACE] + aAfter[RANK_TWO] + aAfter[RANK_BLACK_JOKER] + aAfter[RANK_RED_JOKER];
	pActionOut[143] = static_cast<float>(Singles) / 12.0f;
	pActionOut[144] = static_cast<float>(Pairs) / 8.0f;
	pActionOut[145] = static_cast<float>(Trios) / 6.0f;
	pActionOut[146] = static_cast<float>(Bombs) / 4.0f;
	pActionOut[147] = AfterRocket ? 1.0f : 0.0f;
	pActionOut[148] = static_cast<float>(AfterControl) / 8.0f;

	bool BreaksBomb = false;
	if(!Pass && Play.m_Combination != COMBO_BOMB)
	{
		for(int R = 0; R < 13; R++)
		{
			if(pHand[R] == 4 && aRemove[R] > 0)
			{
				BreaksBomb = true;
				break;
			}
		}
	}
	const bool BreaksRocket = !Pass && Play.m_Combination != COMBO_ROCKET &&
		pHand[RANK_BLACK_JOKER] > 0 && pHand[RANK_RED_JOKER] > 0 &&
		(aRemove[RANK_BLACK_JOKER] > 0 || aRemove[RANK_RED_JOKER] > 0);
	const bool IsBombOrRocket = !Pass && (Play.m_Combination == COMBO_BOMB || Play.m_Combination == COMBO_ROCKET);
	pActionOut[149] = BreaksBomb ? 1.0f : 0.0f;
	pActionOut[150] = BreaksRocket ? 1.0f : 0.0f;
	pActionOut[151] = IsBombOrRocket ? 1.0f : 0.0f;

	// Unbeatable (ignoring bombs) indicator for singles, pairs, trios, bombs, rocket.
	bool Unbeatable = false;
	if(!Pass)
	{
		if(Play.m_Combination == COMBO_ROCKET)
		{
			Unbeatable = true;
		}
		else if(Play.m_Combination == COMBO_BOMB)
		{
			bool HasHigher = (pUnseen[RANK_BLACK_JOKER] > 0 && pUnseen[RANK_RED_JOKER] > 0);
			for(int R = Play.m_MainRank + 1; R < 13 && !HasHigher; R++)
				if(pUnseen[R] >= 4)
					HasHigher = true;
			Unbeatable = !HasHigher;
		}
		else if(Play.m_Combination == COMBO_SINGLE || Play.m_Combination == COMBO_PAIR ||
			Play.m_Combination == COMBO_TRIO || Play.m_Combination == COMBO_TRIO_SINGLE || Play.m_Combination == COMBO_TRIO_PAIR)
		{
			const int Need = Play.m_Combination == COMBO_SINGLE ? 1 : (Play.m_Combination == COMBO_PAIR ? 2 : 3);
			const int TopR = Need == 1 ? 15 : 13;
			bool HasHigher = false;
			for(int R = Play.m_MainRank + 1; R < TopR; R++)
			{
				if(pUnseen[R] >= Need)
				{
					HasHigher = true;
					break;
				}
			}
			Unbeatable = !HasHigher;
		}
	}
	pActionOut[152] = Unbeatable ? 1.0f : 0.0f;
	pActionOut[153] = static_cast<float>(AfterTotal) / 20.0f;
	pActionOut[154] = static_cast<float>(LowSingles) / 8.0f;
	pActionOut[155] = (!Pass) ? static_cast<float>(Play.m_WingSize) / 2.0f : 0.0f;
}

bool CBotNeuralModel::EvaluateObservationWithBelief(const CBotObservation &Observation,
	const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
	std::vector<SNeuralActionEval> &Out, float *pOutBelief108, std::string *pError) const
{
	const int Num = static_cast<int>(CandidatePlays.size());
	if(Num <= 0 || static_cast<int>(CandidateIsPass.size()) != Num)
	{
		if(pError)
			*pError = "invalid candidate count";
		return false;
	}
	if(m_pImpl->m_Version >= 3)
	{
		int Role = 0;
		float aCards[V3_CARD_MATRIX_DIM];
		float aZ[V3_HIST_DIM];
		float aCtx[V3_CTX_DIM];
		float aBMask[V3_BELIEF_DIM];
		float aBKnown[V3_BELIEF_DIM];
		ExtractV3State(Observation, aCards, aZ, aCtx, aBMask, aBKnown, &Role);
		if(Role < 0 || Role >= NumRoles())
		{
			if(pError)
				*pError = "invalid role";
			return false;
		}
		int aHandCounts[15] = {};
		for(const CCard &Card : Observation.m_Hand)
			if(Card.m_Rank < RANK_COUNT)
				aHandCounts[Card.m_Rank]++;
		const int HandEstPlays = EstimatePlaysFromCountsNN(aHandCounts);
		int aPlayed[15] = {};
		for(const CActionRecord &Rec : Observation.m_aHistory)
		{
			if(Rec.m_Type != EActionType::PLAY)
				continue;
			for(const CCard &Card : Rec.m_Cards)
				if(Card.m_Rank < RANK_COUNT)
					aPlayed[Card.m_Rank]++;
		}
		int aUnseen[15];
		for(int R = 0; R < 15; R++)
			aUnseen[R] = std::max(0, (R < 13 ? 4 : 1) - aHandCounts[R] - aPlayed[R]);

		std::vector<float> Actions(static_cast<size_t>(Num) * V3_ACTION_DIM, 0.0f);
		for(int Index = 0; Index < Num; Index++)
			ExtractV3Action(Observation, CandidatePlays[Index], CandidateIsPass[Index] != 0,
				aHandCounts, HandEstPlays, aUnseen, Actions.data() + static_cast<size_t>(Index) * V3_ACTION_DIM);
		std::vector<float> Q(static_cast<size_t>(Num) * 3, 0.0f);
		if(!EvaluateRawV3(Role, aCards, aZ, aCtx, aBMask, aBKnown, Actions.data(), Num, Q.data(), pOutBelief108))
		{
			if(pError)
				*pError = "evaluate v3 failed";
			return false;
		}
		Out.resize(Num);
		auto Symlog = [](double X) {
			return std::copysign(std::log1p(std::fabs(X)), X);
		};
		for(int Index = 0; Index < Num; Index++)
		{
			const double Pw = static_cast<double>(Sigmoid(Q[Index * 3 + 0]));
			const double Qw = static_cast<double>(Q[Index * 3 + 1]);
			const double Ql = static_cast<double>(Q[Index * 3 + 2]);
			const double Ev = Pw * Qw + (1.0 - Pw) * Ql;
			const double Wp = 2.0 * Pw - 1.0;
			Out[Index].m_WinProb = Pw;
			Out[Index].m_QWin = Qw;
			Out[Index].m_QLoss = Ql;
			Out[Index].m_Wp = Wp;
			Out[Index].m_Adp = Ev;
			Out[Index].m_Score = Wp + 0.32 * Symlog(Ev);
		}
		return true;
	}

	if(pOutBelief108)
		std::fill(pOutBelief108, pOutBelief108 + V3_BELIEF_DIM, 0.0f);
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
		const double Wp = static_cast<double>(Q[Index * 2 + 0]);
		const double Adp = static_cast<double>(Q[Index * 2 + 1]);
		Out[Index].m_Wp = Wp;
		Out[Index].m_Adp = Adp;
		Out[Index].m_WinProb = std::max(0.01, std::min(0.99, 0.5 * (Wp + 1.0)));
		Out[Index].m_QWin = std::max(1.0, Adp);
		Out[Index].m_QLoss = std::min(-1.0, Adp);
		Out[Index].m_Score = Wp + 0.08 * std::tanh(Adp * 0.25);
	}
	return true;
}

bool CBotNeuralModel::EvaluateObservation(const CBotObservation &Observation,
	const std::vector<CPlay> &CandidatePlays, const std::vector<char> &CandidateIsPass,
	std::vector<SNeuralActionEval> &Out, std::string *pError) const
{
	return EvaluateObservationWithBelief(Observation, CandidatePlays, CandidateIsPass, Out, nullptr, pError);
}

bool CBotNeuralModel::EvaluatePublicStateValue(const CBotObservation &Observation, double *pOutWinProb, double *pOutEv) const
{
	if(!pOutWinProb || !pOutEv)
		return false;
	if(Observation.m_Seat < 0 || Observation.m_Seat >= Observation.m_SeatCount)
		return false;
	if(Observation.m_State == ESessionState::BIDDING && HasPhaseModels())
	{
		float aEv[4] = {}, aWp[4] = {};
		if(!EvaluateBid(Observation, aEv, aWp))
			return false;
		int Best = 0;
		for(int A = 1; A <= 3; A++)
		{
			if(A <= Observation.m_HighestBid)
				continue;
			if(aEv[A] > aEv[Best])
				Best = A;
		}
		*pOutWinProb = aWp[Best];
		*pOutEv = aEv[Best];
		return true;
	}
	if(Observation.m_State == ESessionState::ROBBING && HasPhaseModels())
	{
		float aEv[2] = {}, aWp[2] = {};
		if(!EvaluateRob(Observation, aEv, aWp))
			return false;
		const int Best = aEv[1] > aEv[0] + 0.30f ? 1 : 0;
		*pOutWinProb = aWp[Best];
		*pOutEv = aEv[Best];
		return true;
	}
	if(Observation.m_State == ESessionState::REVEAL && HasPhaseModels())
	{
		float aEv[2] = {}, aWp[2] = {};
		if(!EvaluateReveal(Observation, aEv, aWp))
			return false;
		const int Best = (aEv[1] > aEv[0] + 0.80f && aWp[1] >= 0.65f) ? 1 : 0;
		*pOutWinProb = aWp[Best];
		*pOutEv = aEv[Best];
		return true;
	}
	if(Observation.m_State != ESessionState::PLAYING || Observation.m_LandlordSeat < 0)
		return false;

	// Quick terminal check from public hand counts.
	if(Observation.m_Hand.empty())
	{
		*pOutWinProb = 1.0;
		*pOutEv = 2.0;
		return true;
	}
	for(int S = 0; S < Observation.m_SeatCount; S++)
	{
		if(S != Observation.m_Seat && Observation.m_aHandCounts[S] == 0)
		{
			const bool SameCamp = (S == Observation.m_LandlordSeat) == (Observation.m_Seat == Observation.m_LandlordSeat);
			*pOutWinProb = SameCamp ? 1.0 : 0.0;
			*pOutEv = SameCamp ? 2.0 : -2.0;
			return true;
		}
	}

	const CPlay Prev = Observation.m_RoundOpen ? CPlay() : Observation.m_LastPlay;
	std::vector<CPlay> Plays = LegalResponses(Observation.m_Hand, Prev);
	// Cap candidates for fast social mood evaluation.
	if(Plays.size() > 24)
		Plays.resize(24);
	std::vector<char> IsPass(Plays.size(), 0);
	if(!Observation.m_RoundOpen || Plays.empty())
	{
		Plays.push_back(CPlay());
		IsPass.push_back(1);
	}
	std::vector<SNeuralActionEval> Evals;
	if(!EvaluateObservation(Observation, Plays, IsPass, Evals) || Evals.empty())
		return false;
	int Best = 0;
	for(size_t i = 1; i < Evals.size(); i++)
	{
		if(Evals[i].Score() > Evals[Best].Score())
			Best = static_cast<int>(i);
	}
	*pOutWinProb = Evals[Best].m_WinProb;
	*pOutEv = Evals[Best].m_Adp;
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
	float aRaw[12];
	ExtractBidFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::BID, aFeat, aRaw))
		return false;
	if(m_pImpl->m_Version >= 4)
	{
		for(int Action = 0; Action < 4; Action++)
		{
			const float Pw = Sigmoid(aRaw[Action * 3 + 0]);
			aOutWp[Action] = Pw;
			aOutEv[Action] = Pw * aRaw[Action * 3 + 1] + (1.0f - Pw) * aRaw[Action * 3 + 2];
		}
		return true;
	}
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
	float aRaw[6];
	ExtractRobFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::ROB, aFeat, aRaw))
		return false;
	if(m_pImpl->m_Version >= 4)
	{
		for(int Action = 0; Action < 2; Action++)
		{
			const float Pw = Sigmoid(aRaw[Action * 3 + 0]);
			aOutWp[Action] = Pw;
			aOutEv[Action] = Pw * aRaw[Action * 3 + 1] + (1.0f - Pw) * aRaw[Action * 3 + 2];
		}
		return true;
	}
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
	float aRaw[6];
	ExtractRevealFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::REVEAL, aFeat, aRaw))
		return false;
	if(m_pImpl->m_Version >= 4)
	{
		for(int Action = 0; Action < 2; Action++)
		{
			const float Pw = Sigmoid(aRaw[Action * 3 + 0]);
			aOutWp[Action] = Pw;
			aOutEv[Action] = Pw * aRaw[Action * 3 + 1] + (1.0f - Pw) * aRaw[Action * 3 + 2];
		}
		return true;
	}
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
	float aRaw[6];
	ExtractDoubleFeatures(Observation, aFeat);
	if(!EvaluatePhaseRaw(EPhaseHead::DOUBLE, aFeat, aRaw))
		return false;
	if(m_pImpl->m_Version >= 4)
	{
		for(int Action = 0; Action < 2; Action++)
		{
			const float Pw = Sigmoid(aRaw[Action * 3 + 0]);
			aOutWp[Action] = Pw;
			aOutEv[Action] = Pw * aRaw[Action * 3 + 1] + (1.0f - Pw) * aRaw[Action * 3 + 2];
		}
		return true;
	}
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

bool LoadRoleModelV3(const uint8_t *pData, size_t PayloadEnd, size_t &Offset, SRoleModelV3 &Role)
{
	if(Offset + 4 > PayloadEnd)
		return false;
	const uint32_t BlobLen = ReadU32(pData, Offset, PayloadEnd);
	if(Offset + BlobLen > PayloadEnd)
		return false;
	const size_t BlobEnd = Offset + BlobLen;

	if(!ReadConv1d(pData, Offset, BlobEnd, Role.m_ConvIn))
		return false;
	if(!ReadConvResBlock(pData, Offset, BlobEnd, Role.m_ConvB1))
		return false;
	if(!ReadConvResBlock(pData, Offset, BlobEnd, Role.m_ConvB2))
		return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Role.m_ConvLn))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_ConvProj))
		return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Role.m_ConvProjLn))
		return false;
	if(!ReadLstmGeneric(pData, Offset, BlobEnd, V3_HIST_STEP_DIM, V3_LSTM_HID, Role.m_Lstm))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_SIn))
		return false;
	if(Offset + 4 > BlobEnd)
		return false;
	const uint32_t NumSBlocks = ReadU32(pData, Offset, BlobEnd);
	if(NumSBlocks != V3_TRUNK_BLOCKS)
		return false;
	Role.m_SBlocks.resize(NumSBlocks);
	for(uint32_t i = 0; i < NumSBlocks; i++)
		if(!ReadMlpResBlock(pData, Offset, BlobEnd, Role.m_SBlocks[i]))
			return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Role.m_SLn))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_BFc1))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_BOut))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_BBack))
		return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Role.m_SFinalLn))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_SBias))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_SScale))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_AIn, true))
		return false;
	if(Offset + 4 > BlobEnd)
		return false;
	const uint32_t NumABlocks = ReadU32(pData, Offset, BlobEnd);
	if(NumABlocks != V3_ACT_BLOCKS)
		return false;
	Role.m_ABlocks.resize(NumABlocks);
	for(uint32_t i = 0; i < NumABlocks; i++)
		if(!ReadMlpResBlock(pData, Offset, BlobEnd, Role.m_ABlocks[i]))
			return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Role.m_ALn))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Role.m_AOut))
		return false;
	if(Offset != BlobEnd)
		return false;

	// Dimension validation.
	if(Role.m_ConvIn.m_InCh != V3_CARD_CHANNELS || Role.m_ConvIn.m_OutCh != V3_CONV_CH)
		return false;
	if(Role.m_ConvProj.m_InDim != V3_CONV_CH * V3_NUM_RANKS || Role.m_ConvProj.m_OutDim != V3_CONV_EMB)
		return false;
	if(Role.m_SIn.m_InDim != V3_CONV_EMB + V3_LSTM_HID + V3_CTX_DIM || Role.m_SIn.m_OutDim != V3_TRUNK_DIM)
		return false;
	if(Role.m_BFc1.m_InDim != V3_TRUNK_DIM || Role.m_BFc1.m_OutDim != V3_BELIEF_HID)
		return false;
	if(Role.m_BOut.m_InDim != V3_BELIEF_HID || Role.m_BOut.m_OutDim != V3_BELIEF_DIM)
		return false;
	if(Role.m_BBack.m_InDim != V3_BELIEF_DIM || Role.m_BBack.m_OutDim != V3_TRUNK_DIM)
		return false;
	if(Role.m_SBias.m_InDim != V3_TRUNK_DIM || Role.m_SBias.m_OutDim != V3_ACT_DIM)
		return false;
	if(Role.m_SScale.m_InDim != V3_TRUNK_DIM || Role.m_SScale.m_OutDim != V3_ACT_DIM)
		return false;
	if(Role.m_AIn.m_InDim != V3_ACTION_DIM || Role.m_AIn.m_OutDim != V3_ACT_DIM)
		return false;
	if(Role.m_AOut.m_InDim != V3_ACT_DIM || Role.m_AOut.m_OutDim != 3)
		return false;
	return true;
}

bool LoadPhaseModelV3(const uint8_t *pData, size_t PayloadEnd, size_t &Offset, EPhaseHead Head, SPhaseModelV3 &Out)
{
	if(Offset + 16 > PayloadEnd)
		return false;
	const uint32_t InDim = ReadU32(pData, Offset, PayloadEnd);
	const uint32_t OutDim = ReadU32(pData, Offset, PayloadEnd);
	const uint32_t HiddenDim = ReadU32(pData, Offset, PayloadEnd);
	const uint32_t BlobLen = ReadU32(pData, Offset, PayloadEnd);
	if(Offset + BlobLen > PayloadEnd)
		return false;
	if(static_cast<int>(InDim) != ExpectedPhaseInDim(Head) ||
		static_cast<int>(OutDim) != ExpectedPhaseOutDimV4(Head) ||
		static_cast<int>(HiddenDim) != V3_PHASE_HIDDEN_DIM)
		return false;
	const size_t BlobEnd = Offset + BlobLen;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_Fc1))
		return false;
	if(!ReadMlpResBlock(pData, Offset, BlobEnd, Out.m_B1))
		return false;
	if(!ReadMlpResBlock(pData, Offset, BlobEnd, Out.m_B2))
		return false;
	if(!ReadLayerNorm(pData, Offset, BlobEnd, Out.m_Ln))
		return false;
	if(!ReadLinear(pData, Offset, BlobEnd, Out.m_FcOut))
		return false;
	if(Offset != BlobEnd)
		return false;
	if(Out.m_Fc1.m_InDim != static_cast<int>(InDim) || Out.m_Fc1.m_OutDim != V3_PHASE_HIDDEN_DIM)
		return false;
	if(Out.m_FcOut.m_InDim != V3_PHASE_HIDDEN_DIM || Out.m_FcOut.m_OutDim != static_cast<int>(OutDim))
		return false;
	Out.m_InDim = static_cast<int>(InDim);
	Out.m_OutDim = static_cast<int>(OutDim);
	Out.m_HiddenDim = static_cast<int>(HiddenDim);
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
	if((Version < 1 || Version > 4) || HeaderSize != 20)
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
	if(Version >= 3)
	{
		pModel->m_pImpl->m_aRolesV3.resize(NumRoles);
		for(uint32_t RoleIdx = 0; RoleIdx < NumRoles; RoleIdx++)
		{
			if(!LoadRoleModelV3(pData, Size, Offset, pModel->m_pImpl->m_aRolesV3[RoleIdx]))
			{
				if(pError)
					*pError = "corrupt v3 role blob";
				return nullptr;
			}
		}
		if(Version == 4)
		{
			if(Offset + 4 > Size)
			{
				if(pError)
					*pError = "truncated v4 phase header";
				return nullptr;
			}
			const uint32_t NumPhases = ReadU32(pData, Offset, Size);
			if(NumPhases != static_cast<uint32_t>(EPhaseHead::COUNT))
			{
				if(pError)
					*pError = "invalid v4 phase head count";
				return nullptr;
			}
			for(uint32_t PhaseIdx = 0; PhaseIdx < NumPhases; PhaseIdx++)
			{
				const EPhaseHead Head = static_cast<EPhaseHead>(PhaseIdx);
				if(!LoadPhaseModelV3(pData, Size, Offset, Head, pModel->m_pImpl->m_aPhasesV3[PhaseIdx]))
				{
					if(pError)
						*pError = "corrupt v4 phase blob";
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
thread_local std::shared_ptr<const CBotNeuralModel> t_pThreadModel;
} // namespace

void SetGlobalExpertModel(std::shared_ptr<const CBotNeuralModel> pModel)
{
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	g_pGlobalModel = std::move(pModel);
}

void SetThreadLocalExpertModel(std::shared_ptr<const CBotNeuralModel> pModel)
{
	t_pThreadModel = std::move(pModel);
}

std::shared_ptr<const CBotNeuralModel> GetGlobalExpertModel()
{
	if(t_pThreadModel != nullptr)
		return t_pThreadModel;
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	return g_pGlobalModel;
}

bool HasGlobalExpertModel()
{
	if(t_pThreadModel != nullptr)
		return true;
	std::lock_guard<std::mutex> Lock(g_ModelMutex);
	return g_pGlobalModel != nullptr;
}

} // namespace doudizhu
