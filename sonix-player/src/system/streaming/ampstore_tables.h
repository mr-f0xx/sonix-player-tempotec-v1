#ifndef AMPSTORE_TABLES_H
#define AMPSTORE_TABLES_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint8_t source;
	uint8_t row_mask;
	uint8_t map[8];
} ampstore_matrix_column_t;

typedef struct {
	uint8_t offset;
	uint8_t basis[8];
	ampstore_matrix_column_t columns[8];
} ampstore_matrix_codec_t;

void ampstore_tables_init(void);

extern const uint8_t adiParamStateData[276];
extern const uint8_t adiParamStoreData[80];
extern const uint8_t adiParamRequestData[1020];
extern const uint8_t adiProvSeedWorkingBase[64];
extern const uint8_t adiProvMixerWorkingBase[64];
extern const uint8_t sapKeyMaterialMask[16];
extern const uint8_t sapAESSBox[256];
extern const uint8_t sapPayloadPadding[11];
extern const uint8_t sapProfilePattern[3];
extern const uint8_t sapMacPairs[4];
extern const uint8_t sapMacRows[4];
extern const uint8_t sapMacRcon[11];
extern const uint8_t sapMacDivisors[12];
extern const uint8_t sapMacWidths[4];
extern const uint8_t sapPairPermutation[16];
extern const uint8_t storeKeyOutputMaps[32];
extern const uint8_t adiEncodedKeyOffsets[16];
extern const uint8_t adiDecodedKeyOffsets[16];
extern const uint32_t adiArithHashInitial[8];
extern const uint32_t adiArithHashRoundConsts[64];
extern const uint32_t sapInitialKeyStream[4];
extern const uint32_t sapKeyStreamCoeffs[4];
extern const int sapMacOffsets[8];
extern const int sapMacRawSources[36];
extern const int sapPairSources[9];
extern const int sapPairOutputs[9];
extern uint8_t ampstore_adiParamEndData[660];
extern uint8_t ampstore_sapAESInvSBox[256];
extern uint8_t ampstore_sapDecoderConstants[2900];
extern uint8_t ampstore_storeWordMask[4];
extern uint32_t ampstore_counterModuli[4];
extern const ampstore_matrix_codec_t ampstore_storeMatrixCodecs[8];
void ampstore_adjust_hardware_seed(uint8_t *state, uint8_t *output, size_t output_len, const uint8_t *parameters);
void ampstore_adjust_hardware_mixer(uint8_t *state, uint8_t *output, size_t output_len, const uint8_t *parameters);

#endif // AMPSTORE_TABLES_H
