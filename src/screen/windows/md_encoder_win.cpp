/*
 * fastcontrol: Native Windows Hardware Video Encoder
 * Primary:  Zero-Copy DirectX 11 NVIDIA NVENC (dynamic nvEncodeAPI64.dll, API 12.1)
 * Fallback: Windows Media Foundation Hardware MFT (Intel QuickSync / AMD AMF / SW fallback)
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <initguid.h>
#include <codecapi.h>

#include "md_win_internal.h"
#include "screen/md_wire.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

/* =========================================================================
 * Self-contained NVIDIA NVENC API 12.1 ABI definitions (MIT, zero SDK deps).
 * Struct layouts and version macros match NVIDIA Video Codec SDK 12.1 exact ABI.
 * ========================================================================= */
namespace nvenc {

#define FC_NVENCAPI __stdcall

typedef void *NV_ENC_INPUT_PTR;
typedef void *NV_ENC_OUTPUT_PTR;
typedef void *NV_ENC_REGISTERED_PTR;
typedef void *NV_ENC_CUSTREAM_PTR;

static constexpr uint32_t kMajorVersion = 12u;
static constexpr uint32_t kMinorVersion = 1u;
static constexpr uint32_t kApiVersion = (kMajorVersion | (kMinorVersion << 24));
static constexpr uint32_t kInfiniteGopLength = 0xffffffffu;

static constexpr uint32_t struct_version(uint32_t ver) {
    return kApiVersion | (ver << 16) | (0x7u << 28);
}

static const GUID kCodecH264Guid = {
    0x6bc82762u, 0x4e63u, 0x4ca4u, {0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf}
};
static const GUID kCodecHevcGuid = {
    0x790cdc88u, 0x4522u, 0x4d7bu, {0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03}
};
static const GUID kH264ProfileHighGuid = {
    0xe7cbc309u, 0x4f7au, 0x4b89u, {0xaf, 0x2a, 0xd5, 0x37, 0xc9, 0x2b, 0xe3, 0x10}
};
static const GUID kHevcProfileMainGuid = {
    0xb514c39au, 0xb55bu, 0x40fau, {0x87, 0x8f, 0xf1, 0x25, 0x3b, 0x4d, 0xfd, 0xec}
};
static const GUID kHevcProfileFrextGuid = {
    0x51ec32b5u, 0x1b4cu, 0x453cu, {0x9c, 0xbd, 0xb6, 0x16, 0xbd, 0x62, 0x13, 0x41}
};
static const GUID kPresetP1Guid = {
    0xfc0a8d3eu, 0x45f8u, 0x4cf8u, {0x80, 0xc7, 0x29, 0x88, 0x71, 0x59, 0x0e, 0xbf}
};
static const GUID kPresetP2Guid = {
    0xf581cfb8u, 0x88d6u, 0x4381u, {0x93, 0xf0, 0xdf, 0x13, 0xf9, 0xc2, 0x7d, 0xab}
};
static const GUID kPresetP3Guid = {
    0x36850110u, 0x3a07u, 0x441fu, {0x94, 0xd5, 0x36, 0x70, 0x63, 0x1f, 0x91, 0xf6}
};

enum NVENCSTATUS : uint32_t {
    NV_ENC_SUCCESS = 0,
    NV_ENC_ERR_NO_ENCODE_DEVICE = 1,
    NV_ENC_ERR_UNSUPPORTED_DEVICE = 2,
    NV_ENC_ERR_INVALID_ENCODERDEVICE = 3,
    NV_ENC_ERR_INVALID_DEVICE = 4,
    NV_ENC_ERR_DEVICE_NOT_EXIST = 5,
    NV_ENC_ERR_INVALID_PTR = 6,
    NV_ENC_ERR_INVALID_EVENT = 7,
    NV_ENC_ERR_INVALID_PARAM = 8,
    NV_ENC_ERR_INVALID_CALL = 9,
    NV_ENC_ERR_OUT_OF_MEMORY = 10,
    NV_ENC_ERR_ENCODER_NOT_INITIALIZED = 11,
    NV_ENC_ERR_UNSUPPORTED_PARAM = 12,
    NV_ENC_ERR_LOCK_BUSY = 13,
    NV_ENC_ERR_NOT_ENOUGH_BUFFER = 14,
    NV_ENC_ERR_INVALID_VERSION = 15,
    NV_ENC_ERR_MAP_FAILED = 16,
    NV_ENC_ERR_NEED_MORE_INPUT = 17,
    NV_ENC_ERR_ENCODER_BUSY = 18
};

enum NV_ENC_PARAMS_FRAME_FIELD_MODE : uint32_t {
    NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME = 0x01
};

enum NV_ENC_PARAMS_RC_MODE : uint32_t {
    NV_ENC_PARAMS_RC_CONSTQP = 0x0,
    NV_ENC_PARAMS_RC_VBR = 0x1,
    NV_ENC_PARAMS_RC_CBR = 0x2
};

enum NV_ENC_MULTI_PASS : uint32_t {
    NV_ENC_MULTI_PASS_DISABLED = 0x0,
    NV_ENC_TWO_PASS_QUARTER_RESOLUTION = 0x1,
    NV_ENC_TWO_PASS_FULL_RESOLUTION = 0x2
};

enum NV_ENC_OUTPUT_STATS_LEVEL : uint32_t {
    NV_ENC_OUTPUT_STATS_NONE = 0
};

enum NV_ENC_QP_MAP_MODE : uint32_t {
    NV_ENC_QP_MAP_DISABLED = 0x0
};

enum NV_ENC_PIC_STRUCT : uint32_t {
    NV_ENC_PIC_STRUCT_FRAME = 0x01
};

enum NV_ENC_DISPLAY_PIC_STRUCT : uint32_t {
    NV_ENC_PIC_STRUCT_DISPLAY_FRAME = 0x00
};

enum NV_ENC_PIC_TYPE : uint32_t {
    NV_ENC_PIC_TYPE_P = 0x0,
    NV_ENC_PIC_TYPE_B = 0x01,
    NV_ENC_PIC_TYPE_I = 0x02,
    NV_ENC_PIC_TYPE_IDR = 0x03,
    NV_ENC_PIC_TYPE_UNKNOWN = 0xFF
};

enum NV_ENC_MV_PRECISION : uint32_t {
    NV_ENC_MV_PRECISION_DEFAULT = 0x0,
    NV_ENC_MV_PRECISION_QUARTER_PEL = 0x03
};

enum NV_ENC_BUFFER_FORMAT : uint32_t {
    NV_ENC_BUFFER_FORMAT_UNDEFINED = 0x00000000,
    NV_ENC_BUFFER_FORMAT_NV12 = 0x00000001,
    NV_ENC_BUFFER_FORMAT_ARGB = 0x01000000
};

enum NV_ENC_LEVEL : uint32_t {
    NV_ENC_LEVEL_AUTOSELECT = 0,
    NV_ENC_TIER_HEVC_MAIN = 0
};

enum NV_ENC_PIC_FLAGS : uint32_t {
    NV_ENC_PIC_FLAG_FORCEINTRA = 0x1,
    NV_ENC_PIC_FLAG_FORCEIDR = 0x2,
    NV_ENC_PIC_FLAG_OUTPUT_SPSPPS = 0x4,
    NV_ENC_PIC_FLAG_EOS = 0x8
};

enum NV_ENC_MEMORY_HEAP : uint32_t {
    NV_ENC_MEMORY_HEAP_AUTOSELECT = 0
};

enum NV_ENC_BFRAME_REF_MODE : uint32_t {
    NV_ENC_BFRAME_REF_MODE_DISABLED = 0x0
};

enum NV_ENC_H264_ENTROPY_CODING_MODE : uint32_t {
    NV_ENC_H264_ENTROPY_CODING_MODE_AUTOSELECT = 0x0,
    NV_ENC_H264_ENTROPY_CODING_MODE_CABAC = 0x1
};

enum NV_ENC_H264_BDIRECT_MODE : uint32_t {
    NV_ENC_H264_BDIRECT_MODE_AUTOSELECT = 0x0
};

enum NV_ENC_H264_FMO_MODE : uint32_t {
    NV_ENC_H264_FMO_AUTOSELECT = 0x0
};

enum NV_ENC_H264_ADAPTIVE_TRANSFORM_MODE : uint32_t {
    NV_ENC_H264_ADAPTIVE_TRANSFORM_AUTOSELECT = 0x0
};

enum NV_ENC_STEREO_PACKING_MODE : uint32_t {
    NV_ENC_STEREO_PACKING_MODE_NONE = 0x0
};

enum NV_ENC_INPUT_RESOURCE_TYPE : uint32_t {
    NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX = 0x0
};

enum NV_ENC_BUFFER_USAGE : uint32_t {
    NV_ENC_INPUT_IMAGE = 0x0
};

enum NV_ENC_DEVICE_TYPE : uint32_t {
    NV_ENC_DEVICE_TYPE_DIRECTX = 0x0
};

enum NV_ENC_NUM_REF_FRAMES : uint32_t {
    NV_ENC_NUM_REF_FRAMES_AUTOSELECT = 0x0
};

enum NV_ENC_HEVC_CUSIZE : uint32_t {
    NV_ENC_HEVC_CUSIZE_AUTOSELECT = 0
};

enum NV_ENC_AV1_PART_SIZE : uint32_t {
    NV_ENC_AV1_PART_SIZE_AUTOSELECT = 0
};

enum NV_ENC_VUI_VIDEO_FORMAT : uint32_t {
    NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED = 5
};

enum NV_ENC_VUI_COLOR_PRIMARIES : uint32_t {
    NV_ENC_VUI_COLOR_PRIMARIES_BT709 = 1
};

enum NV_ENC_VUI_TRANSFER_CHARACTERISTIC : uint32_t {
    NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709 = 1
};

enum NV_ENC_VUI_MATRIX_COEFFS : uint32_t {
    NV_ENC_VUI_MATRIX_COEFFS_BT709 = 1
};

enum NV_ENC_TUNING_INFO : uint32_t {
    NV_ENC_TUNING_INFO_UNDEFINED = 0,
    NV_ENC_TUNING_INFO_HIGH_QUALITY = 1,
    NV_ENC_TUNING_INFO_LOW_LATENCY = 2,
    NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY = 3
};

struct NV_ENC_CREATE_BITSTREAM_BUFFER {
    uint32_t version;
    uint32_t size;
    NV_ENC_MEMORY_HEAP memoryHeap;
    uint32_t reserved;
    NV_ENC_OUTPUT_PTR bitstreamBuffer;
    void *bitstreamBufferPtr;
    uint32_t reserved1[58];
    void *reserved2[64];
};
static constexpr uint32_t kCreateBitstreamBufferVer = struct_version(1u);

struct NV_ENC_QP {
    uint32_t qpInterP;
    uint32_t qpInterB;
    uint32_t qpIntra;
};

struct NV_ENC_RC_PARAMS {
    uint32_t version;
    NV_ENC_PARAMS_RC_MODE rateControlMode;
    NV_ENC_QP constQP;
    uint32_t averageBitRate;
    uint32_t maxBitRate;
    uint32_t vbvBufferSize;
    uint32_t vbvInitialDelay;
    uint32_t enableMinQP : 1;
    uint32_t enableMaxQP : 1;
    uint32_t enableInitialRCQP : 1;
    uint32_t enableAQ : 1;
    uint32_t reservedBitField1 : 1;
    uint32_t enableLookahead : 1;
    uint32_t disableIadapt : 1;
    uint32_t disableBadapt : 1;
    uint32_t enableTemporalAQ : 1;
    uint32_t zeroReorderDelay : 1;
    uint32_t enableNonRefP : 1;
    uint32_t strictGOPTarget : 1;
    uint32_t aqStrength : 4;
    uint32_t enableExtLookahead : 1;
    uint32_t reservedBitFields : 15;
    NV_ENC_QP minQP;
    NV_ENC_QP maxQP;
    NV_ENC_QP initialRCQP;
    uint32_t temporallayerIdxMask;
    uint8_t temporalLayerQP[8];
    uint8_t targetQuality;
    uint8_t targetQualityLSB;
    uint16_t lookaheadDepth;
    uint8_t lowDelayKeyFrameScale;
    int8_t yDcQPIndexOffset;
    int8_t uDcQPIndexOffset;
    int8_t vDcQPIndexOffset;
    NV_ENC_QP_MAP_MODE qpMapMode;
    NV_ENC_MULTI_PASS multiPass;
    uint32_t alphaLayerBitrateRatio;
    int8_t cbQPIndexOffset;
    int8_t crQPIndexOffset;
    uint16_t reserved2;
    uint32_t reserved[4];
};
static constexpr uint32_t kRcParamsVer = struct_version(1u);

struct NV_ENC_CLOCK_TIMESTAMP_SET {
    uint32_t countingType : 1;
    uint32_t discontinuityFlag : 1;
    uint32_t cntDroppedFrames : 1;
    uint32_t nFrames : 8;
    uint32_t secondsValue : 6;
    uint32_t minutesValue : 6;
    uint32_t hoursValue : 5;
    uint32_t reserved2 : 4;
    uint32_t timeOffset;
};

struct NV_ENC_TIME_CODE {
    NV_ENC_DISPLAY_PIC_STRUCT displayPicStruct;
    NV_ENC_CLOCK_TIMESTAMP_SET clockTimestamp[3];
};

struct NV_ENC_CONFIG_VUI_PARAMETERS {
    uint32_t overscanInfoPresentFlag;
    uint32_t overscanInfo;
    uint32_t videoSignalTypePresentFlag;
    NV_ENC_VUI_VIDEO_FORMAT videoFormat;
    uint32_t videoFullRangeFlag;
    uint32_t colourDescriptionPresentFlag;
    NV_ENC_VUI_COLOR_PRIMARIES colourPrimaries;
    NV_ENC_VUI_TRANSFER_CHARACTERISTIC transferCharacteristics;
    NV_ENC_VUI_MATRIX_COEFFS colourMatrix;
    uint32_t chromaSampleLocationFlag;
    uint32_t chromaSampleLocationTop;
    uint32_t chromaSampleLocationBot;
    uint32_t bitstreamRestrictionFlag;
    uint32_t timingInfoPresentFlag;
    uint32_t numUnitInTicks;
    uint32_t timeScale;
    uint32_t reserved[12];
};

struct NVENC_EXTERNAL_ME_HINT_COUNTS_PER_BLOCKTYPE {
    uint32_t numCandsPerBlk16x16 : 4;
    uint32_t numCandsPerBlk16x8 : 4;
    uint32_t numCandsPerBlk8x16 : 4;
    uint32_t numCandsPerBlk8x8 : 4;
    uint32_t numCandsPerSb : 8;
    uint32_t reserved : 8;
    uint32_t reserved1[3];
};

struct NVENC_EXTERNAL_ME_HINT {
    int32_t mvx : 12;
    int32_t mvy : 10;
    int32_t refidx : 5;
    int32_t dir : 1;
    int32_t partType : 2;
    int32_t lastofPart : 1;
    int32_t lastOfMB : 1;
};

struct NVENC_EXTERNAL_ME_SB_HINT {
    int16_t refidx : 5;
    int16_t direction : 1;
    int16_t bi : 1;
    int16_t partition_type : 3;
    int16_t x8 : 3;
    int16_t last_of_cu : 1;
    int16_t last_of_sb : 1;
    int16_t reserved0 : 1;
    int16_t mvx : 14;
    int16_t cu_size : 2;
    int16_t mvy : 12;
    int16_t y8 : 3;
    int16_t reserved1 : 1;
};

struct NV_ENC_CONFIG_H264 {
    uint32_t enableTemporalSVC : 1;
    uint32_t enableStereoMVC : 1;
    uint32_t hierarchicalPFrames : 1;
    uint32_t hierarchicalBFrames : 1;
    uint32_t outputBufferingPeriodSEI : 1;
    uint32_t outputPictureTimingSEI : 1;
    uint32_t outputAUD : 1;
    uint32_t disableSPSPPS : 1;
    uint32_t outputFramePackingSEI : 1;
    uint32_t outputRecoveryPointSEI : 1;
    uint32_t enableIntraRefresh : 1;
    uint32_t enableConstrainedEncoding : 1;
    uint32_t repeatSPSPPS : 1;
    uint32_t enableVFR : 1;
    uint32_t enableLTR : 1;
    uint32_t qpPrimeYZeroTransformBypassFlag : 1;
    uint32_t useConstrainedIntraPred : 1;
    uint32_t enableFillerDataInsertion : 1;
    uint32_t disableSVCPrefixNalu : 1;
    uint32_t enableScalabilityInfoSEI : 1;
    uint32_t singleSliceIntraRefresh : 1;
    uint32_t enableTimeCode : 1;
    uint32_t reservedBitFields : 10;
    uint32_t level;
    uint32_t idrPeriod;
    uint32_t separateColourPlaneFlag;
    uint32_t disableDeblockingFilterIDC;
    uint32_t numTemporalLayers;
    uint32_t spsId;
    uint32_t ppsId;
    NV_ENC_H264_ADAPTIVE_TRANSFORM_MODE adaptiveTransformMode;
    NV_ENC_H264_FMO_MODE fmoMode;
    NV_ENC_H264_BDIRECT_MODE bdirectMode;
    NV_ENC_H264_ENTROPY_CODING_MODE entropyCodingMode;
    NV_ENC_STEREO_PACKING_MODE stereoMode;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFrames;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    NV_ENC_CONFIG_VUI_PARAMETERS h264VUIParameters;
    uint32_t ltrNumFrames;
    uint32_t ltrTrustMode;
    uint32_t chromaFormatIDC;
    uint32_t maxTemporalLayers;
    NV_ENC_BFRAME_REF_MODE useBFramesAsRef;
    NV_ENC_NUM_REF_FRAMES numRefL0;
    NV_ENC_NUM_REF_FRAMES numRefL1;
    uint32_t reserved1[267];
    void *reserved2[64];
};

struct NV_ENC_CONFIG_HEVC {
    uint32_t level;
    uint32_t tier;
    NV_ENC_HEVC_CUSIZE minCUSize;
    NV_ENC_HEVC_CUSIZE maxCUSize;
    uint32_t useConstrainedIntraPred : 1;
    uint32_t disableDeblockAcrossSliceBoundary : 1;
    uint32_t outputBufferingPeriodSEI : 1;
    uint32_t outputPictureTimingSEI : 1;
    uint32_t outputAUD : 1;
    uint32_t enableLTR : 1;
    uint32_t disableSPSPPS : 1;
    uint32_t repeatSPSPPS : 1;
    uint32_t enableIntraRefresh : 1;
    uint32_t chromaFormatIDC : 2;
    uint32_t pixelBitDepthMinus8 : 3;
    uint32_t enableFillerDataInsertion : 1;
    uint32_t enableConstrainedEncoding : 1;
    uint32_t enableAlphaLayerEncoding : 1;
    uint32_t singleSliceIntraRefresh : 1;
    uint32_t outputRecoveryPointSEI : 1;
    uint32_t outputTimeCodeSEI : 1;
    uint32_t reserved : 12;
    uint32_t idrPeriod;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFramesInDPB;
    uint32_t ltrNumFrames;
    uint32_t vpsId;
    uint32_t spsId;
    uint32_t ppsId;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    uint32_t maxTemporalLayersMinus1;
    NV_ENC_CONFIG_VUI_PARAMETERS hevcVUIParameters;
    uint32_t ltrTrustMode;
    NV_ENC_BFRAME_REF_MODE useBFramesAsRef;
    NV_ENC_NUM_REF_FRAMES numRefL0;
    NV_ENC_NUM_REF_FRAMES numRefL1;
    uint32_t reserved1[214];
    void *reserved2[64];
};

struct NV_ENC_FILM_GRAIN_PARAMS_AV1 {
    uint32_t applyGrain : 1;
    uint32_t chromaScalingFromLuma : 1;
    uint32_t overlapFlag : 1;
    uint32_t clipToRestrictedRange : 1;
    uint32_t grainScalingMinus8 : 2;
    uint32_t arCoeffLag : 2;
    uint32_t numYPoints : 4;
    uint32_t numCbPoints : 4;
    uint32_t numCrPoints : 4;
    uint32_t arCoeffShiftMinus6 : 2;
    uint32_t grainScaleShift : 2;
    uint32_t reserved1 : 8;
    uint8_t pointYValue[14];
    uint8_t pointYScaling[14];
    uint8_t pointCbValue[10];
    uint8_t pointCbScaling[10];
    uint8_t pointCrValue[10];
    uint8_t pointCrScaling[10];
    uint8_t arCoeffsYPlus128[24];
    uint8_t arCoeffsCbPlus128[25];
    uint8_t arCoeffsCrPlus128[25];
    uint8_t reserved2[2];
    uint8_t cbMult;
    uint8_t cbLumaMult;
    uint16_t cbOffset;
    uint8_t crMult;
    uint8_t crLumaMult;
    uint16_t crOffset;
};

struct NV_ENC_CONFIG_AV1 {
    uint32_t level;
    uint32_t tier;
    NV_ENC_AV1_PART_SIZE minPartSize;
    NV_ENC_AV1_PART_SIZE maxPartSize;
    uint32_t outputAnnexBFormat : 1;
    uint32_t enableTimingInfo : 1;
    uint32_t enableDecoderModelInfo : 1;
    uint32_t enableFrameIdNumbers : 1;
    uint32_t disableSeqHdr : 1;
    uint32_t repeatSeqHdr : 1;
    uint32_t enableIntraRefresh : 1;
    uint32_t chromaFormatIDC : 2;
    uint32_t enableBitstreamPadding : 1;
    uint32_t enableCustomTileConfig : 1;
    uint32_t enableFilmGrainParams : 1;
    uint32_t inputPixelBitDepthMinus8 : 3;
    uint32_t pixelBitDepthMinus8 : 3;
    uint32_t reserved : 14;
    uint32_t idrPeriod;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFramesInDPB;
    uint32_t numTileColumns;
    uint32_t numTileRows;
    uint32_t *tileWidths;
    uint32_t *tileHeights;
    uint32_t maxTemporalLayersMinus1;
    NV_ENC_VUI_COLOR_PRIMARIES colorPrimaries;
    NV_ENC_VUI_TRANSFER_CHARACTERISTIC transferCharacteristics;
    NV_ENC_VUI_MATRIX_COEFFS matrixCoefficients;
    uint32_t colorRange;
    uint32_t chromaSamplePosition;
    NV_ENC_BFRAME_REF_MODE useBFramesAsRef;
    NV_ENC_FILM_GRAIN_PARAMS_AV1 *filmGrainParams;
    NV_ENC_NUM_REF_FRAMES numFwdRefs;
    NV_ENC_NUM_REF_FRAMES numBwdRefs;
    uint32_t reserved1[235];
    void *reserved2[62];
};

struct NV_ENC_CONFIG_H264_MEONLY {
    uint32_t bitfields;
    uint32_t reserved1[255];
    void *reserved2[64];
};

struct NV_ENC_CONFIG_HEVC_MEONLY {
    uint32_t reserved[256];
    void *reserved1[64];
};

union NV_ENC_CODEC_CONFIG {
    NV_ENC_CONFIG_H264 h264Config;
    NV_ENC_CONFIG_HEVC hevcConfig;
    NV_ENC_CONFIG_AV1 av1Config;
    NV_ENC_CONFIG_H264_MEONLY h264MeOnlyConfig;
    NV_ENC_CONFIG_HEVC_MEONLY hevcMeOnlyConfig;
    uint32_t reserved[320];
};

struct NV_ENC_CONFIG {
    uint32_t version;
    GUID profileGUID;
    uint32_t gopLength;
    int32_t frameIntervalP;
    uint32_t monoChromeEncoding;
    NV_ENC_PARAMS_FRAME_FIELD_MODE frameFieldMode;
    NV_ENC_MV_PRECISION mvPrecision;
    NV_ENC_RC_PARAMS rcParams;
    NV_ENC_CODEC_CONFIG encodeCodecConfig;
    uint32_t reserved[278];
    void *reserved2[64];
};
static constexpr uint32_t kConfigVer = (struct_version(8u) | (1u << 31));

struct NV_ENC_INITIALIZE_PARAMS {
    uint32_t version;
    GUID encodeGUID;
    GUID presetGUID;
    uint32_t encodeWidth;
    uint32_t encodeHeight;
    uint32_t darWidth;
    uint32_t darHeight;
    uint32_t frameRateNum;
    uint32_t frameRateDen;
    uint32_t enableEncodeAsync;
    uint32_t enablePTD;
    uint32_t reportSliceOffsets : 1;
    uint32_t enableSubFrameWrite : 1;
    uint32_t enableExternalMEHints : 1;
    uint32_t enableMEOnlyMode : 1;
    uint32_t enableWeightedPrediction : 1;
    uint32_t splitEncodeMode : 4;
    uint32_t enableOutputInVidmem : 1;
    uint32_t enableReconFrameOutput : 1;
    uint32_t enableOutputStats : 1;
    uint32_t reservedBitFields : 20;
    uint32_t privDataSize;
    void *privData;
    NV_ENC_CONFIG *encodeConfig;
    uint32_t maxEncodeWidth;
    uint32_t maxEncodeHeight;
    NVENC_EXTERNAL_ME_HINT_COUNTS_PER_BLOCKTYPE maxMEHintCountsPerBlock[2];
    NV_ENC_TUNING_INFO tuningInfo;
    NV_ENC_BUFFER_FORMAT bufferFormat;
    uint32_t numStateBuffers;
    NV_ENC_OUTPUT_STATS_LEVEL outputStatsLevel;
    uint32_t reserved[285];
    void *reserved2[64];
};
static constexpr uint32_t kInitializeParamsVer = (struct_version(6u) | (1u << 31));

struct NV_ENC_RECONFIGURE_PARAMS {
    uint32_t version;
    NV_ENC_INITIALIZE_PARAMS reInitEncodeParams;
    uint32_t resetEncoder : 1;
    uint32_t forceIDR : 1;
    uint32_t reserved : 30;
};
static constexpr uint32_t kReconfigureParamsVer = (struct_version(1u) | (1u << 31));

struct NV_ENC_PRESET_CONFIG {
    uint32_t version;
    NV_ENC_CONFIG presetCfg;
    uint32_t reserved1[255];
    void *reserved2[64];
};
static constexpr uint32_t kPresetConfigVer = (struct_version(4u) | (1u << 31));

struct NV_ENC_PIC_PARAMS_MVC {
    uint32_t version;
    uint32_t viewID;
    uint32_t temporalID;
    uint32_t priorityID;
    uint32_t reserved1[12];
    void *reserved2[8];
};

union NV_ENC_PIC_PARAMS_H264_EXT {
    NV_ENC_PIC_PARAMS_MVC mvcPicParams;
    uint32_t reserved1[32];
};

struct NV_ENC_SEI_PAYLOAD {
    uint32_t payloadSize;
    uint32_t payloadType;
    uint8_t *payload;
};

struct NV_ENC_PIC_PARAMS_H264 {
    uint32_t displayPOCSyntax;
    uint32_t reserved3;
    uint32_t refPicFlag;
    uint32_t colourPlaneId;
    uint32_t forceIntraRefreshWithFrameCnt;
    uint32_t constrainedFrame : 1;
    uint32_t sliceModeDataUpdate : 1;
    uint32_t ltrMarkFrame : 1;
    uint32_t ltrUseFrames : 1;
    uint32_t reservedBitFields : 28;
    uint8_t *sliceTypeData;
    uint32_t sliceTypeArrayCnt;
    uint32_t seiPayloadArrayCnt;
    NV_ENC_SEI_PAYLOAD *seiPayloadArray;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    uint32_t ltrMarkFrameIdx;
    uint32_t ltrUseFrameBitmap;
    uint32_t ltrUsageMode;
    uint32_t forceIntraSliceCount;
    uint32_t *forceIntraSliceIdx;
    NV_ENC_PIC_PARAMS_H264_EXT h264ExtPicParams;
    NV_ENC_TIME_CODE timeCode;
    uint32_t reserved[203];
    void *reserved2[61];
};

struct NV_ENC_PIC_PARAMS_HEVC {
    uint32_t displayPOCSyntax;
    uint32_t refPicFlag;
    uint32_t temporalId;
    uint32_t forceIntraRefreshWithFrameCnt;
    uint32_t constrainedFrame : 1;
    uint32_t sliceModeDataUpdate : 1;
    uint32_t ltrMarkFrame : 1;
    uint32_t ltrUseFrames : 1;
    uint32_t reservedBitFields : 28;
    uint8_t *sliceTypeData;
    uint32_t sliceTypeArrayCnt;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    uint32_t ltrMarkFrameIdx;
    uint32_t ltrUseFrameBitmap;
    uint32_t ltrUsageMode;
    uint32_t seiPayloadArrayCnt;
    uint32_t reserved;
    NV_ENC_SEI_PAYLOAD *seiPayloadArray;
    NV_ENC_TIME_CODE timeCode;
    uint32_t reserved2[237];
    void *reserved3[61];
};

struct NV_ENC_PIC_PARAMS_AV1 {
    uint32_t displayPOCSyntax;
    uint32_t refPicFlag;
    uint32_t temporalId;
    uint32_t forceIntraRefreshWithFrameCnt;
    uint32_t bitfields;
    uint32_t numTileColumns;
    uint32_t numTileRows;
    uint32_t *tileWidths;
    uint32_t *tileHeights;
    uint32_t obuPayloadArrayCnt;
    uint32_t reserved;
    NV_ENC_SEI_PAYLOAD *obuPayloadArray;
    NV_ENC_FILM_GRAIN_PARAMS_AV1 *filmGrainParams;
    uint32_t reserved2[247];
    void *reserved3[61];
};

union NV_ENC_CODEC_PIC_PARAMS {
    NV_ENC_PIC_PARAMS_H264 h264PicParams;
    NV_ENC_PIC_PARAMS_HEVC hevcPicParams;
    NV_ENC_PIC_PARAMS_AV1 av1PicParams;
    uint32_t reserved[256];
};

struct NV_ENC_PIC_PARAMS {
    uint32_t version;
    uint32_t inputWidth;
    uint32_t inputHeight;
    uint32_t inputPitch;
    uint32_t encodePicFlags;
    uint32_t frameIdx;
    uint64_t inputTimeStamp;
    uint64_t inputDuration;
    NV_ENC_INPUT_PTR inputBuffer;
    NV_ENC_OUTPUT_PTR outputBitstream;
    void *completionEvent;
    NV_ENC_BUFFER_FORMAT bufferFmt;
    NV_ENC_PIC_STRUCT pictureStruct;
    NV_ENC_PIC_TYPE pictureType;
    NV_ENC_CODEC_PIC_PARAMS codecPicParams;
    NVENC_EXTERNAL_ME_HINT_COUNTS_PER_BLOCKTYPE meHintCountsPerBlock[2];
    NVENC_EXTERNAL_ME_HINT *meExternalHints;
    uint32_t reserved1[6];
    void *reserved2[2];
    int8_t *qpDeltaMap;
    uint32_t qpDeltaMapSize;
    uint32_t reservedBitFields;
    uint16_t meHintRefPicDist[2];
    NV_ENC_INPUT_PTR alphaBuffer;
    NVENC_EXTERNAL_ME_SB_HINT *meExternalSbHints;
    uint32_t meSbHintsCount;
    uint32_t stateBufferIdx;
    NV_ENC_OUTPUT_PTR outputReconBuffer;
    uint32_t reserved3[284];
    void *reserved4[57];
};
static constexpr uint32_t kPicParamsVer = (struct_version(6u) | (1u << 31));

struct NV_ENC_LOCK_BITSTREAM {
    uint32_t version;
    uint32_t doNotWait : 1;
    uint32_t ltrFrame : 1;
    uint32_t getRCStats : 1;
    uint32_t reservedBitFields : 29;
    void *outputBitstream;
    uint32_t *sliceOffsets;
    uint32_t frameIdx;
    uint32_t hwEncodeStatus;
    uint32_t numSlices;
    uint32_t bitstreamSizeInBytes;
    uint64_t outputTimeStamp;
    uint64_t outputDuration;
    void *bitstreamBufferPtr;
    NV_ENC_PIC_TYPE pictureType;
    NV_ENC_PIC_STRUCT pictureStruct;
    uint32_t frameAvgQP;
    uint32_t frameSatd;
    uint32_t ltrFrameIdx;
    uint32_t ltrFrameBitmap;
    uint32_t temporalId;
    uint32_t intraMBCount;
    uint32_t interMBCount;
    int32_t averageMVX;
    int32_t averageMVY;
    uint32_t alphaLayerSizeInBytes;
    uint32_t outputStatsPtrSize;
    void *outputStatsPtr;
    uint32_t frameIdxDisplay;
    uint32_t reserved1[220];
    void *reserved2[63];
    uint32_t reservedInternal[8];
};
static constexpr uint32_t kLockBitstreamVer = (struct_version(1u) | (1u << 31));

struct NV_ENC_MAP_INPUT_RESOURCE {
    uint32_t version;
    uint32_t subResourceIndex;
    void *inputResource;
    NV_ENC_REGISTERED_PTR registeredResource;
    NV_ENC_INPUT_PTR mappedResource;
    NV_ENC_BUFFER_FORMAT mappedBufferFmt;
    uint32_t reserved1[251];
    void *reserved2[63];
};
static constexpr uint32_t kMapInputResourceVer = struct_version(4u);

struct NV_ENC_REGISTER_RESOURCE {
    uint32_t version;
    NV_ENC_INPUT_RESOURCE_TYPE resourceType;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t subResourceIndex;
    void *resourceToRegister;
    NV_ENC_REGISTERED_PTR registeredResource;
    NV_ENC_BUFFER_FORMAT bufferFormat;
    NV_ENC_BUFFER_USAGE bufferUsage;
    void *pInputFencePoint;
    uint32_t chromaOffset[2];
    uint32_t reserved1[245];
    void *reserved2[61];
};
static constexpr uint32_t kRegisterResourceVer = struct_version(4u);

struct NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS {
    uint32_t version;
    NV_ENC_DEVICE_TYPE deviceType;
    void *device;
    void *reserved;
    uint32_t apiVersion;
    uint32_t reserved1[253];
    void *reserved2[64];
};
static constexpr uint32_t kOpenEncodeSessionExParamsVer = struct_version(1u);

typedef NVENCSTATUS (FC_NVENCAPI *PNVENCGETENCODEGUIDCOUNT)(void *, uint32_t *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCGETENCODEGUIDS)(void *, GUID *, uint32_t, uint32_t *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCGETENCODEPRESETCONFIG)(void *, GUID, GUID, NV_ENC_PRESET_CONFIG *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCGETENCODEPRESETCONFIGEX)(void *, GUID, GUID, NV_ENC_TUNING_INFO, NV_ENC_PRESET_CONFIG *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCINITIALIZEENCODER)(void *, NV_ENC_INITIALIZE_PARAMS *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCCREATEBITSTREAMBUFFER)(void *, NV_ENC_CREATE_BITSTREAM_BUFFER *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCDESTROYBITSTREAMBUFFER)(void *, NV_ENC_OUTPUT_PTR);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCENCODEPICTURE)(void *, NV_ENC_PIC_PARAMS *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCLOCKBITSTREAM)(void *, NV_ENC_LOCK_BITSTREAM *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCUNLOCKBITSTREAM)(void *, NV_ENC_OUTPUT_PTR);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCMAPINPUTRESOURCE)(void *, NV_ENC_MAP_INPUT_RESOURCE *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCUNMAPINPUTRESOURCE)(void *, NV_ENC_INPUT_PTR);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCDESTROYENCODER)(void *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCOPENENCODESESSIONEX)(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS *, void **);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCREGISTERRESOURCE)(void *, NV_ENC_REGISTER_RESOURCE *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCUNREGISTERRESOURCE)(void *, NV_ENC_REGISTERED_PTR);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCRECONFIGUREENCODER)(void *, NV_ENC_RECONFIGURE_PARAMS *);
typedef const char *(FC_NVENCAPI *PNVENCGETLASTERROR)(void *);

struct NV_ENCODE_API_FUNCTION_LIST {
    uint32_t version;
    uint32_t reserved;
    void *nvEncOpenEncodeSession;
    PNVENCGETENCODEGUIDCOUNT nvEncGetEncodeGUIDCount;
    void *nvEncGetEncodeProfileGUIDCount;
    void *nvEncGetEncodeProfileGUIDs;
    PNVENCGETENCODEGUIDS nvEncGetEncodeGUIDs;
    void *nvEncGetInputFormatCount;
    void *nvEncGetInputFormats;
    void *nvEncGetEncodeCaps;
    void *nvEncGetEncodePresetCount;
    void *nvEncGetEncodePresetGUIDs;
    PNVENCGETENCODEPRESETCONFIG nvEncGetEncodePresetConfig;
    PNVENCINITIALIZEENCODER nvEncInitializeEncoder;
    void *nvEncCreateInputBuffer;
    void *nvEncDestroyInputBuffer;
    PNVENCCREATEBITSTREAMBUFFER nvEncCreateBitstreamBuffer;
    PNVENCDESTROYBITSTREAMBUFFER nvEncDestroyBitstreamBuffer;
    PNVENCENCODEPICTURE nvEncEncodePicture;
    PNVENCLOCKBITSTREAM nvEncLockBitstream;
    PNVENCUNLOCKBITSTREAM nvEncUnlockBitstream;
    void *nvEncLockInputBuffer;
    void *nvEncUnlockInputBuffer;
    void *nvEncGetEncodeStats;
    void *nvEncGetSequenceParams;
    void *nvEncRegisterAsyncEvent;
    void *nvEncUnregisterAsyncEvent;
    PNVENCMAPINPUTRESOURCE nvEncMapInputResource;
    PNVENCUNMAPINPUTRESOURCE nvEncUnmapInputResource;
    PNVENCDESTROYENCODER nvEncDestroyEncoder;
    void *nvEncInvalidateRefFrames;
    PNVENCOPENENCODESESSIONEX nvEncOpenEncodeSessionEx;
    PNVENCREGISTERRESOURCE nvEncRegisterResource;
    PNVENCUNREGISTERRESOURCE nvEncUnregisterResource;
    PNVENCRECONFIGUREENCODER nvEncReconfigureEncoder;
    void *reserved1;
    void *nvEncCreateMVBuffer;
    void *nvEncDestroyMVBuffer;
    void *nvEncRunMotionEstimationOnly;
    PNVENCGETLASTERROR nvEncGetLastErrorString;
    void *nvEncSetIOCudaStreams;
    PNVENCGETENCODEPRESETCONFIGEX nvEncGetEncodePresetConfigEx;
    void *nvEncGetSequenceParamEx;
    void *nvEncRestoreEncoderState;
    void *nvEncLookaheadPicture;
    void *reserved2[275];
};
static constexpr uint32_t kFunctionListVer = struct_version(2u);

typedef NVENCSTATUS (FC_NVENCAPI *PNVENCODEAPIGETMAXSUPPORTEDVERSION)(uint32_t *);
typedef NVENCSTATUS (FC_NVENCAPI *PNVENCODEAPICREATEINSTANCE)(NV_ENCODE_API_FUNCTION_LIST *);

} /* namespace nvenc */

template <typename T>
static void safe_release(T *&p) {
    if (p != nullptr) {
        p->Release();
        p = nullptr;
    }
}

static uint16_t align_even_dim(uint16_t v, uint16_t min_v, uint16_t max_v) {
    if (v < min_v) v = min_v;
    if (v > max_v) v = max_v;
    v = (uint16_t)(v & ~1u);
    if (v < min_v) v = (uint16_t)((min_v + 1u) & ~1u);
    return v;
}

static uint32_t clamp_bitrate_kbps(uint32_t kbps) {
    if (kbps < 500u) return 500u;
    if (kbps > 65000u) return 65000u;
    return kbps;
}

static uint16_t clamp_fps(uint32_t fps) {
    if (fps < 10u) return 10u;
    if (fps > 144u) return 144u;
    return (uint16_t)fps;
}

static uint32_t compute_vbv_bits(uint32_t bitrate_kbps, uint16_t fps) {
    uint64_t bps = (uint64_t)bitrate_kbps * 1000ULL;
    uint64_t per_frame = bps / (uint64_t)(fps > 0u ? fps : 60u);
    /* Allow crisp 200-400 KB desktop IDR keyframes without crushing QP on 120 FPS VBV. */
    uint64_t vbv = per_frame * 8ULL;
    uint64_t min_vbv = (bitrate_kbps >= 6000u) ? 2000000ULL : 512000ULL; /* 250 KB at >=6 Mbps */
    if (vbv < min_vbv) vbv = min_vbv;
    uint64_t max_vbv = bps / 2ULL; /* Cap at 500 ms buffer */
    if (max_vbv < min_vbv) max_vbv = min_vbv;
    if (vbv > max_vbv) vbv = max_vbv;
    if (vbv > 0x7fffffffULL) vbv = 0x7fffffffULL;
    return (uint32_t)vbv;
}

static size_t find_annexb_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *out_sc_len = 3u;
                return i;
            }
            if (i + 4u <= len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    *out_sc_len = 0u;
    return len;
}

struct MdWinEncoder {
    MdWinEncoderBackend backend = MD_WIN_ENC_NONE;
    MdVideoCodec codec = MD_CODEC_HEVC;
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint16_t fps = 60u;
    uint32_t bitrate_kbps = 14000u;
    bool chroma_444 = false;
    uint32_t preferred_dxgi_fmt = (uint32_t)DXGI_FORMAT_NV12;
    MdEncodedFrameCallback cb = nullptr;
    void *cb_ctx = nullptr;

    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *ctx = nullptr;

    std::atomic<bool> force_idr{true};
    bool sent_first_keyframe = false;

    /* NVENC backend state */
    HMODULE nv_dll = nullptr;
    nvenc::NV_ENCODE_API_FUNCTION_LIST nv_fn{};
    void *nv_enc = nullptr;
    nvenc::NV_ENC_OUTPUT_PTR nv_bs = nullptr;
    nvenc::NV_ENC_CONFIG nv_cfg{};
    nvenc::NV_ENC_INITIALIZE_PARAMS nv_init{};
    ID3D11Texture2D *nv_reg_tex = nullptr;
    nvenc::NV_ENC_REGISTERED_PTR nv_reg_res = nullptr;

    /* Media Foundation MFT fallback state */
    bool mf_started = false;
    IMFActivate *mf_activate = nullptr;
    IMFTransform *mf_mft = nullptr;
    IMFMediaEventGenerator *mf_evgen = nullptr;
    ICodecAPI *mf_codec_api = nullptr;
    IMFDXGIDeviceManager *mf_dxgi_mgr = nullptr;
    UINT mf_dxgi_reset_token = 0u;
    bool mf_is_async = false;
    bool mf_use_d3d = false;
    bool mf_stream_started = false;
    ID3D11Texture2D *mf_staging = nullptr;
    std::vector<uint8_t> mf_cached_headers;
    std::vector<uint8_t> mf_out_scratch;
};

/* =========================================================================
 * NVENC Implementation
 * ========================================================================= */

static void nvenc_unregister_cached_tex(MdWinEncoder *enc) {
    if (enc->nv_reg_res != nullptr && enc->nv_enc != nullptr && enc->nv_fn.nvEncUnregisterResource != nullptr) {
        (void)enc->nv_fn.nvEncUnregisterResource(enc->nv_enc, enc->nv_reg_res);
    }
    enc->nv_reg_res = nullptr;
    safe_release(enc->nv_reg_tex);
}

static void nvenc_cleanup(MdWinEncoder *enc) {
    if (enc->nv_enc != nullptr && enc->nv_fn.nvEncEncodePicture != nullptr) {
        nvenc::NV_ENC_PIC_PARAMS eos{};
        eos.version = nvenc::kPicParamsVer;
        eos.encodePicFlags = nvenc::NV_ENC_PIC_FLAG_EOS;
        (void)enc->nv_fn.nvEncEncodePicture(enc->nv_enc, &eos);
    }
    nvenc_unregister_cached_tex(enc);
    if (enc->nv_bs != nullptr && enc->nv_enc != nullptr && enc->nv_fn.nvEncDestroyBitstreamBuffer != nullptr) {
        (void)enc->nv_fn.nvEncDestroyBitstreamBuffer(enc->nv_enc, enc->nv_bs);
    }
    enc->nv_bs = nullptr;
    if (enc->nv_enc != nullptr && enc->nv_fn.nvEncDestroyEncoder != nullptr) {
        (void)enc->nv_fn.nvEncDestroyEncoder(enc->nv_enc);
    }
    enc->nv_enc = nullptr;
    if (enc->nv_dll != nullptr) {
        FreeLibrary(enc->nv_dll);
        enc->nv_dll = nullptr;
    }
}

static bool nvenc_codec_supported(MdWinEncoder *enc, const GUID &target_guid) {
    if (!enc->nv_fn.nvEncGetEncodeGUIDCount || !enc->nv_fn.nvEncGetEncodeGUIDs) {
        return true;
    }
    uint32_t count = 0u;
    if (enc->nv_fn.nvEncGetEncodeGUIDCount(enc->nv_enc, &count) != nvenc::NV_ENC_SUCCESS || count == 0u) {
        return false;
    }
    if (count > 32u) count = 32u;
    std::vector<GUID> guids(count);
    uint32_t out_count = 0u;
    if (enc->nv_fn.nvEncGetEncodeGUIDs(enc->nv_enc, guids.data(), count, &out_count) != nvenc::NV_ENC_SUCCESS) {
        return false;
    }
    for (uint32_t i = 0u; i < out_count && i < count; ++i) {
        if (std::memcmp(&guids[i], &target_guid, sizeof(GUID)) == 0) {
            return true;
        }
    }
    return false;
}

static bool nvenc_try_init(MdWinEncoder *enc) {
    enc->nv_dll = LoadLibraryA("nvEncodeAPI64.dll");
    if (!enc->nv_dll) {
        return false;
    }

    auto get_max_ver = reinterpret_cast<nvenc::PNVENCODEAPIGETMAXSUPPORTEDVERSION>(
        reinterpret_cast<void *>(GetProcAddress(enc->nv_dll, "NvEncodeAPIGetMaxSupportedVersion")));
    auto create_inst = reinterpret_cast<nvenc::PNVENCODEAPICREATEINSTANCE>(
        reinterpret_cast<void *>(GetProcAddress(enc->nv_dll, "NvEncodeAPICreateInstance")));
    if (!get_max_ver || !create_inst) {
        nvenc_cleanup(enc);
        return false;
    }

    uint32_t max_ver = 0u;
    if (get_max_ver(&max_ver) != nvenc::NV_ENC_SUCCESS) {
        nvenc_cleanup(enc);
        return false;
    }
    uint32_t drv_major = max_ver >> 4u;
    uint32_t drv_minor = max_ver & 0xFu;
    if (drv_major < nvenc::kMajorVersion ||
        (drv_major == nvenc::kMajorVersion && drv_minor < nvenc::kMinorVersion)) {
        nvenc_cleanup(enc);
        return false;
    }

    std::memset(&enc->nv_fn, 0, sizeof(enc->nv_fn));
    enc->nv_fn.version = nvenc::kFunctionListVer;
    if (create_inst(&enc->nv_fn) != nvenc::NV_ENC_SUCCESS) {
        nvenc_cleanup(enc);
        return false;
    }
    if (!enc->nv_fn.nvEncOpenEncodeSessionEx ||
        !enc->nv_fn.nvEncInitializeEncoder ||
        !enc->nv_fn.nvEncCreateBitstreamBuffer ||
        !enc->nv_fn.nvEncRegisterResource ||
        !enc->nv_fn.nvEncMapInputResource ||
        !enc->nv_fn.nvEncEncodePicture ||
        !enc->nv_fn.nvEncLockBitstream ||
        !enc->nv_fn.nvEncUnlockBitstream ||
        !enc->nv_fn.nvEncUnmapInputResource ||
        !enc->nv_fn.nvEncUnregisterResource ||
        !enc->nv_fn.nvEncDestroyBitstreamBuffer ||
        !enc->nv_fn.nvEncDestroyEncoder) {
        nvenc_cleanup(enc);
        return false;
    }

    nvenc::NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_p{};
    open_p.version = nvenc::kOpenEncodeSessionExParamsVer;
    open_p.deviceType = nvenc::NV_ENC_DEVICE_TYPE_DIRECTX;
    open_p.device = enc->device;
    open_p.apiVersion = nvenc::kApiVersion;

    if (enc->nv_fn.nvEncOpenEncodeSessionEx(&open_p, &enc->nv_enc) != nvenc::NV_ENC_SUCCESS || !enc->nv_enc) {
        nvenc_cleanup(enc);
        return false;
    }

    const GUID codec_guid = (enc->codec == MD_CODEC_HEVC) ? nvenc::kCodecHevcGuid : nvenc::kCodecH264Guid;
    if (!nvenc_codec_supported(enc, codec_guid)) {
        nvenc_cleanup(enc);
        return false;
    }

    /* Prefer P3 LOW_LATENCY for crisp desktop text (<2.5 ms on Turing/Ampere+), falling back to P2/P1. */
    const GUID preset_candidates[3] = {nvenc::kPresetP3Guid, nvenc::kPresetP2Guid, nvenc::kPresetP1Guid};
    const nvenc::NV_ENC_TUNING_INFO tuning_candidates[2] = {
        nvenc::NV_ENC_TUNING_INFO_LOW_LATENCY,
        nvenc::NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY
    };

    nvenc::NV_ENC_PRESET_CONFIG preset_cfg{};
    GUID chosen_preset = nvenc::kPresetP1Guid;
    nvenc::NV_ENC_TUNING_INFO chosen_tuning = nvenc::NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    bool got_preset = false;

    if (enc->nv_fn.nvEncGetEncodePresetConfigEx != nullptr) {
        for (int ti = 0; ti < 2 && !got_preset; ++ti) {
            for (int pi = 0; pi < 3 && !got_preset; ++pi) {
                std::memset(&preset_cfg, 0, sizeof(preset_cfg));
                preset_cfg.version = nvenc::kPresetConfigVer;
                preset_cfg.presetCfg.version = nvenc::kConfigVer;
                if (enc->nv_fn.nvEncGetEncodePresetConfigEx(
                        enc->nv_enc, codec_guid, preset_candidates[pi],
                        tuning_candidates[ti], &preset_cfg) == nvenc::NV_ENC_SUCCESS) {
                    chosen_preset = preset_candidates[pi];
                    chosen_tuning = tuning_candidates[ti];
                    got_preset = true;
                }
            }
        }
    }
    if (!got_preset && enc->nv_fn.nvEncGetEncodePresetConfig != nullptr) {
        std::memset(&preset_cfg, 0, sizeof(preset_cfg));
        preset_cfg.version = nvenc::kPresetConfigVer;
        preset_cfg.presetCfg.version = nvenc::kConfigVer;
        if (enc->nv_fn.nvEncGetEncodePresetConfig(
                enc->nv_enc, codec_guid, nvenc::kPresetP1Guid, &preset_cfg) == nvenc::NV_ENC_SUCCESS) {
            chosen_preset = nvenc::kPresetP1Guid;
            chosen_tuning = nvenc::NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
            got_preset = true;
        }
    }
    if (!got_preset) {
        nvenc_cleanup(enc);
        return false;
    }

    bool want_444 = (enc->chroma_444 && enc->codec == MD_CODEC_HEVC);
    enc->nv_cfg = preset_cfg.presetCfg;
    enc->nv_cfg.version = nvenc::kConfigVer;
    enc->nv_cfg.profileGUID = (enc->codec == MD_CODEC_HEVC)
                                  ? (want_444 ? nvenc::kHevcProfileFrextGuid : nvenc::kHevcProfileMainGuid)
                                  : nvenc::kH264ProfileHighGuid;
    enc->nv_cfg.gopLength = nvenc::kInfiniteGopLength;
    enc->nv_cfg.frameIntervalP = 1; /* IPPP, zero B-frames */
    enc->nv_cfg.frameFieldMode = nvenc::NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    uint32_t max_kbps = clamp_bitrate_kbps((enc->bitrate_kbps * 3u) / 2u);
    enc->nv_cfg.rcParams.version = nvenc::kRcParamsVer;
    enc->nv_cfg.rcParams.rateControlMode = nvenc::NV_ENC_PARAMS_RC_VBR;
    enc->nv_cfg.rcParams.averageBitRate = enc->bitrate_kbps * 1000u;
    enc->nv_cfg.rcParams.maxBitRate = max_kbps * 1000u;
    enc->nv_cfg.rcParams.vbvBufferSize = compute_vbv_bits(enc->bitrate_kbps, enc->fps);
    enc->nv_cfg.rcParams.vbvInitialDelay = enc->nv_cfg.rcParams.vbvBufferSize;
    enc->nv_cfg.rcParams.multiPass = nvenc::NV_ENC_MULTI_PASS_DISABLED;
    enc->nv_cfg.rcParams.zeroReorderDelay = 1u;
    enc->nv_cfg.rcParams.enableLookahead = 0u;
    enc->nv_cfg.rcParams.lookaheadDepth = 0u;
    /* Spatial AQ on HEVC is unsupported on Turing (GTX 16xx) and fails nvEncInitializeEncoder. */
    enc->nv_cfg.rcParams.enableAQ = (enc->codec == MD_CODEC_H264) ? 1u : 0u;
    enc->nv_cfg.rcParams.aqStrength = (enc->codec == MD_CODEC_H264) ? 8u : 0u;
    enc->nv_cfg.rcParams.enableTemporalAQ = 0u;
    enc->nv_cfg.rcParams.enableMinQP = 1u;
    enc->nv_cfg.rcParams.minQP = {12u, 14u, 12u};
    enc->nv_cfg.rcParams.enableMaxQP = 1u;
    enc->nv_cfg.rcParams.maxQP = {30u, 32u, 24u};
    enc->nv_cfg.rcParams.lowDelayKeyFrameScale = 0u;

    if (enc->codec == MD_CODEC_HEVC) {
        auto &hc = enc->nv_cfg.encodeCodecConfig.hevcConfig;
        hc.level = nvenc::NV_ENC_LEVEL_AUTOSELECT;
        hc.tier = nvenc::NV_ENC_TIER_HEVC_MAIN;
        hc.idrPeriod = nvenc::kInfiniteGopLength;
        hc.maxNumRefFramesInDPB = 1u;
        hc.chromaFormatIDC = want_444 ? 3u : 1u;
        hc.pixelBitDepthMinus8 = 0u;
        hc.disableSPSPPS = 0u;
        hc.repeatSPSPPS = 1u;
        hc.outputAUD = 0u;
        hc.enableFillerDataInsertion = 0u;
        hc.sliceMode = 0u;
        hc.sliceModeData = 0u;
        hc.hevcVUIParameters.videoSignalTypePresentFlag = 1u;
        hc.hevcVUIParameters.videoFormat = nvenc::NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        hc.hevcVUIParameters.videoFullRangeFlag = 0u;
        hc.hevcVUIParameters.colourDescriptionPresentFlag = 1u;
        hc.hevcVUIParameters.colourPrimaries = nvenc::NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        hc.hevcVUIParameters.transferCharacteristics = nvenc::NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        hc.hevcVUIParameters.colourMatrix = nvenc::NV_ENC_VUI_MATRIX_COEFFS_BT709;
        hc.hevcVUIParameters.chromaSampleLocationFlag = 1u;
        hc.hevcVUIParameters.chromaSampleLocationTop = 0u;
        hc.hevcVUIParameters.chromaSampleLocationBot = 0u;
    } else {
        auto &hc = enc->nv_cfg.encodeCodecConfig.h264Config;
        hc.level = nvenc::NV_ENC_LEVEL_AUTOSELECT;
        hc.idrPeriod = nvenc::kInfiniteGopLength;
        hc.maxNumRefFrames = 1u;
        hc.chromaFormatIDC = 1u;
        hc.disableSPSPPS = 0u;
        hc.repeatSPSPPS = 1u;
        hc.outputAUD = 0u;
        hc.enableFillerDataInsertion = 0u;
        hc.sliceMode = 0u;
        hc.sliceModeData = 0u;
        hc.entropyCodingMode = nvenc::NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
        hc.h264VUIParameters.videoSignalTypePresentFlag = 1u;
        hc.h264VUIParameters.videoFormat = nvenc::NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        hc.h264VUIParameters.videoFullRangeFlag = 0u;
        hc.h264VUIParameters.colourDescriptionPresentFlag = 1u;
        hc.h264VUIParameters.colourPrimaries = nvenc::NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        hc.h264VUIParameters.transferCharacteristics = nvenc::NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        hc.h264VUIParameters.colourMatrix = nvenc::NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }

    std::memset(&enc->nv_init, 0, sizeof(enc->nv_init));
    enc->nv_init.version = nvenc::kInitializeParamsVer;
    enc->nv_init.encodeGUID = codec_guid;
    enc->nv_init.presetGUID = chosen_preset;
    enc->nv_init.encodeWidth = enc->width;
    enc->nv_init.encodeHeight = enc->height;
    enc->nv_init.darWidth = enc->width;
    enc->nv_init.darHeight = enc->height;
    enc->nv_init.frameRateNum = enc->fps;
    enc->nv_init.frameRateDen = 1u;
    enc->nv_init.enableEncodeAsync = 0u;
    enc->nv_init.enablePTD = 1u;
    enc->nv_init.encodeConfig = &enc->nv_cfg;
    enc->nv_init.maxEncodeWidth = enc->width;
    enc->nv_init.maxEncodeHeight = enc->height;
    enc->nv_init.tuningInfo = chosen_tuning;

    nvenc::NVENCSTATUS st = enc->nv_fn.nvEncInitializeEncoder(enc->nv_enc, &enc->nv_init);
    if (st != nvenc::NV_ENC_SUCCESS) {
        /* Retry with optional AQ/QP clamps cleared before ever falling back. */
        enc->nv_cfg.rcParams.enableAQ = 0u;
        enc->nv_cfg.rcParams.aqStrength = 0u;
        enc->nv_cfg.rcParams.enableMinQP = 0u;
        enc->nv_cfg.rcParams.enableMaxQP = 0u;
        st = enc->nv_fn.nvEncInitializeEncoder(enc->nv_enc, &enc->nv_init);
    }
    if (st != nvenc::NV_ENC_SUCCESS && want_444) {
        /* Fall back cleanly to standard HEVC 4:2:0 if GPU does not support FRExt 4:4:4. */
        want_444 = false;
        enc->chroma_444 = false;
        enc->nv_cfg.profileGUID = nvenc::kHevcProfileMainGuid;
        enc->nv_cfg.encodeCodecConfig.hevcConfig.chromaFormatIDC = 1u;
        enc->nv_cfg.rcParams.enableMinQP = 1u;
        enc->nv_cfg.rcParams.enableMaxQP = 1u;
        st = enc->nv_fn.nvEncInitializeEncoder(enc->nv_enc, &enc->nv_init);
        if (st != nvenc::NV_ENC_SUCCESS) {
            enc->nv_cfg.rcParams.enableMinQP = 0u;
            enc->nv_cfg.rcParams.enableMaxQP = 0u;
            st = enc->nv_fn.nvEncInitializeEncoder(enc->nv_enc, &enc->nv_init);
        }
    }
    if (st != nvenc::NV_ENC_SUCCESS) {
        nvenc_cleanup(enc);
        return false;
    }

    nvenc::NV_ENC_CREATE_BITSTREAM_BUFFER bs_p{};
    bs_p.version = nvenc::kCreateBitstreamBufferVer;
    if (enc->nv_fn.nvEncCreateBitstreamBuffer(enc->nv_enc, &bs_p) != nvenc::NV_ENC_SUCCESS ||
        bs_p.bitstreamBuffer == nullptr) {
        nvenc_cleanup(enc);
        return false;
    }
    enc->nv_bs = bs_p.bitstreamBuffer;
    enc->backend = MD_WIN_ENC_NVENC;
    enc->chroma_444 = want_444;
    enc->preferred_dxgi_fmt = want_444 ? (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM : (uint32_t)DXGI_FORMAT_NV12;
    return true;
}

static MdStatus nvenc_encode_texture(MdWinEncoder *enc,
                                     ID3D11Texture2D *tex,
                                     uint32_t frame_id,
                                     uint64_t pts_us,
                                     uint64_t capture_start_us,
                                     bool want_idr) {
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);

    nvenc::NV_ENC_BUFFER_FORMAT nv_fmt = nvenc::NV_ENC_BUFFER_FORMAT_NV12;
    if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        nv_fmt = nvenc::NV_ENC_BUFFER_FORMAT_ARGB;
    } else if (desc.Format != DXGI_FORMAT_NV12) {
        return MD_ERR_UNSUPPORTED;
    }

    if (enc->nv_reg_tex != tex || enc->nv_reg_res == nullptr) {
        nvenc_unregister_cached_tex(enc);
        nvenc::NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = nvenc::kRegisterResourceVer;
        reg.resourceType = nvenc::NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width = desc.Width;
        reg.height = desc.Height;
        reg.pitch = 0u;
        reg.subResourceIndex = 0u;
        reg.resourceToRegister = tex;
        reg.bufferFormat = nv_fmt;
        reg.bufferUsage = nvenc::NV_ENC_INPUT_IMAGE;

        if (enc->nv_fn.nvEncRegisterResource(enc->nv_enc, &reg) != nvenc::NV_ENC_SUCCESS ||
            reg.registeredResource == nullptr) {
            return MD_ERR_IO;
        }
        tex->AddRef();
        enc->nv_reg_tex = tex;
        enc->nv_reg_res = reg.registeredResource;
    }

    nvenc::NV_ENC_MAP_INPUT_RESOURCE map_p{};
    map_p.version = nvenc::kMapInputResourceVer;
    map_p.registeredResource = enc->nv_reg_res;
    if (enc->nv_fn.nvEncMapInputResource(enc->nv_enc, &map_p) != nvenc::NV_ENC_SUCCESS ||
        map_p.mappedResource == nullptr) {
        return MD_ERR_IO;
    }

    nvenc::NV_ENC_PIC_PARAMS pic{};
    pic.version = nvenc::kPicParamsVer;
    pic.inputWidth = enc->width;
    pic.inputHeight = enc->height;
    pic.inputPitch = enc->width;
    pic.inputBuffer = map_p.mappedResource;
    pic.outputBitstream = enc->nv_bs;
    pic.bufferFmt = map_p.mappedBufferFmt;
    pic.pictureStruct = nvenc::NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = frame_id;
    pic.inputTimeStamp = pts_us;
    pic.inputDuration = (enc->fps > 0u) ? (1000000ULL / (uint64_t)enc->fps) : 16667ULL;

    if (want_idr || !enc->sent_first_keyframe) {
        pic.encodePicFlags = nvenc::NV_ENC_PIC_FLAG_FORCEIDR | nvenc::NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    nvenc::NVENCSTATUS enc_st = enc->nv_fn.nvEncEncodePicture(enc->nv_enc, &pic);
    if (enc_st != nvenc::NV_ENC_SUCCESS) {
        (void)enc->nv_fn.nvEncUnmapInputResource(enc->nv_enc, map_p.mappedResource);
        if (enc_st == nvenc::NV_ENC_ERR_NEED_MORE_INPUT) {
            return MD_OK;
        }
        return MD_ERR_IO;
    }

    nvenc::NV_ENC_LOCK_BITSTREAM lock_p{};
    lock_p.version = nvenc::kLockBitstreamVer;
    lock_p.outputBitstream = enc->nv_bs;
    lock_p.doNotWait = 0u;

    nvenc::NVENCSTATUS lock_st = enc->nv_fn.nvEncLockBitstream(enc->nv_enc, &lock_p);
    if (lock_st != nvenc::NV_ENC_SUCCESS) {
        (void)enc->nv_fn.nvEncUnmapInputResource(enc->nv_enc, map_p.mappedResource);
        return MD_ERR_IO;
    }

    const uint8_t *bs_ptr = reinterpret_cast<const uint8_t *>(lock_p.bitstreamBufferPtr);
    size_t bs_len = (size_t)lock_p.bitstreamSizeInBytes;
    bool is_kf = (lock_p.pictureType == nvenc::NV_ENC_PIC_TYPE_IDR ||
                  lock_p.pictureType == nvenc::NV_ENC_PIC_TYPE_I);

    if (bs_ptr != nullptr && bs_len > 0u && bs_len <= MD_MAX_VIDEO_FRAME_LEN) {
        if (is_kf) {
            enc->sent_first_keyframe = true;
        }
        uint64_t now_us = md_now_us();
        uint32_t elapsed_us = (now_us >= capture_start_us)
                                  ? (uint32_t)(now_us - capture_start_us)
                                  : 0u;
        if (enc->cb != nullptr) {
            enc->cb(enc->cb_ctx,
                    bs_ptr,
                    bs_len,
                    frame_id,
                    pts_us,
                    enc->codec,
                    enc->width,
                    enc->height,
                    is_kf,
                    elapsed_us);
        }
    }

    (void)enc->nv_fn.nvEncUnlockBitstream(enc->nv_enc, enc->nv_bs);
    (void)enc->nv_fn.nvEncUnmapInputResource(enc->nv_enc, map_p.mappedResource);
    return MD_OK;
}

static MdStatus nvenc_reconfigure(MdWinEncoder *enc, uint32_t bitrate_kbps, uint32_t fps) {
    if (!enc->nv_enc || !enc->nv_fn.nvEncReconfigureEncoder) {
        return MD_ERR_UNSUPPORTED;
    }
    if (bitrate_kbps > 0u) {
        enc->bitrate_kbps = clamp_bitrate_kbps(bitrate_kbps);
    }
    if (fps >= 10u && fps <= 144u) {
        enc->fps = clamp_fps(fps);
    }

    uint32_t max_kbps = clamp_bitrate_kbps((enc->bitrate_kbps * 3u) / 2u);
    enc->nv_cfg.rcParams.averageBitRate = enc->bitrate_kbps * 1000u;
    enc->nv_cfg.rcParams.maxBitRate = max_kbps * 1000u;
    enc->nv_cfg.rcParams.vbvBufferSize = compute_vbv_bits(enc->bitrate_kbps, enc->fps);
    enc->nv_cfg.rcParams.vbvInitialDelay = enc->nv_cfg.rcParams.vbvBufferSize;
    enc->nv_init.frameRateNum = enc->fps;
    enc->nv_init.frameRateDen = 1u;
    enc->nv_init.encodeConfig = &enc->nv_cfg;

    nvenc::NV_ENC_RECONFIGURE_PARAMS rec{};
    rec.version = nvenc::kReconfigureParamsVer;
    rec.reInitEncodeParams = enc->nv_init;
    rec.resetEncoder = 0u;
    rec.forceIDR = 0u;

    nvenc::NVENCSTATUS st = enc->nv_fn.nvEncReconfigureEncoder(enc->nv_enc, &rec);
    return (st == nvenc::NV_ENC_SUCCESS) ? MD_OK : MD_ERR_IO;
}

/* =========================================================================
 * Media Foundation Hardware MFT Fallback Implementation
 * ========================================================================= */

static void mft_cleanup(MdWinEncoder *enc) {
    if (enc->mf_mft != nullptr) {
        if (enc->mf_stream_started) {
            (void)enc->mf_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            (void)enc->mf_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            enc->mf_stream_started = false;
        }
    }
    safe_release(enc->mf_staging);
    safe_release(enc->mf_codec_api);
    safe_release(enc->mf_evgen);
    safe_release(enc->mf_mft);
    if (enc->mf_activate != nullptr) {
        (void)enc->mf_activate->ShutdownObject();
        safe_release(enc->mf_activate);
    }
    safe_release(enc->mf_dxgi_mgr);
    if (enc->mf_started) {
        (void)MFShutdown();
        enc->mf_started = false;
    }
    enc->mf_cached_headers.clear();
    enc->mf_out_scratch.clear();
}

static void mft_set_u32_prop(ICodecAPI *api, const GUID &guid, uint32_t val) {
    if (!api) return;
    VARIANT v;
    std::memset(&v, 0, sizeof(v));
    v.vt = VT_UI4;
    v.ulVal = val;
    (void)api->SetValue(&guid, &v);
}

static void mft_set_bool_prop(ICodecAPI *api, const GUID &guid, bool val) {
    if (!api) return;
    VARIANT v;
    std::memset(&v, 0, sizeof(v));
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    (void)api->SetValue(&guid, &v);
}

static bool mft_try_activate_with_flags(MdWinEncoder *enc, UINT32 enum_flags) {
    MFT_REGISTER_TYPE_INFO in_info{};
    in_info.guidMajorType = MFMediaType_Video;
    in_info.guidSubtype = MFVideoFormat_NV12;

    MFT_REGISTER_TYPE_INFO out_info{};
    out_info.guidMajorType = MFMediaType_Video;
    out_info.guidSubtype = (enc->codec == MD_CODEC_HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    IMFActivate **activates = nullptr;
    UINT32 count = 0u;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                           enum_flags,
                           &in_info,
                           &out_info,
                           &activates,
                           &count);
    if (FAILED(hr) || count == 0u || activates == nullptr) {
        if (activates != nullptr) CoTaskMemFree(activates);
        return false;
    }

    bool ok = false;
    for (UINT32 i = 0u; i < count && !ok; ++i) {
        IMFTransform *mft = nullptr;
        hr = activates[i]->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void **>(&mft));
        if (FAILED(hr) || mft == nullptr) {
            continue;
        }

        IMFAttributes *attrs = nullptr;
        UINT32 is_async = 0u;
        if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs != nullptr) {
            (void)attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async);
            if (is_async != 0u) {
                (void)attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attrs->Release();
        }

        IMFMediaEventGenerator *evgen = nullptr;
        if (is_async != 0u) {
            if (FAILED(mft->QueryInterface(__uuidof(IMFMediaEventGenerator),
                                           reinterpret_cast<void **>(&evgen))) || !evgen) {
                mft->Release();
                (void)activates[i]->ShutdownObject();
                continue;
            }
        }

        /* Optional DXGI device manager for zero-copy GPU hardware MFT */
        bool use_d3d = false;
        IMFDXGIDeviceManager *dxgi_mgr = nullptr;
        UINT reset_token = 0u;
        if ((enum_flags & MFT_ENUM_FLAG_HARDWARE) != 0u && enc->device != nullptr) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) && dxgi_mgr != nullptr) {
                if (SUCCEEDED(dxgi_mgr->ResetDevice(enc->device, reset_token)) &&
                    SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                  reinterpret_cast<ULONG_PTR>(dxgi_mgr)))) {
                    use_d3d = true;
                } else {
                    safe_release(dxgi_mgr);
                }
            }
        }

        ICodecAPI *capi = nullptr;
        (void)mft->QueryInterface(__uuidof(ICodecAPI), reinterpret_cast<void **>(&capi));
        if (capi != nullptr) {
            mft_set_bool_prop(capi, CODECAPI_AVLowLatencyMode, true);
            mft_set_u32_prop(capi, CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
            mft_set_u32_prop(capi, CODECAPI_AVEncCommonMeanBitRate, enc->bitrate_kbps * 1000u);
            mft_set_u32_prop(capi, CODECAPI_AVEncMPVDefaultBPictureCount, 0u);
            mft_set_u32_prop(capi, CODECAPI_AVEncMPVGOPSize, (uint32_t)enc->fps * 10u);
            mft_set_u32_prop(capi, CODECAPI_AVEncCommonQualityVsSpeed, 33u);
        }

        IMFMediaType *out_type = nullptr;
        IMFMediaType *in_type = nullptr;
        hr = MFCreateMediaType(&out_type);
        if (SUCCEEDED(hr) && out_type != nullptr) {
            (void)out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)out_type->SetGUID(MF_MT_SUBTYPE, out_info.guidSubtype);
            (void)out_type->SetUINT32(MF_MT_AVG_BITRATE, enc->bitrate_kbps * 1000u);
            (void)out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            (void)MFSetAttributeSize(out_type, MF_MT_FRAME_SIZE, enc->width, enc->height);
            (void)MFSetAttributeRatio(out_type, MF_MT_FRAME_RATE, enc->fps, 1u);
            (void)MFSetAttributeRatio(out_type, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
            if (enc->codec == MD_CODEC_H264) {
                (void)out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
            }
            hr = mft->SetOutputType(0, out_type, 0);
        }
        if (SUCCEEDED(hr)) {
            hr = MFCreateMediaType(&in_type);
            if (SUCCEEDED(hr) && in_type != nullptr) {
                (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                (void)in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                (void)in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                (void)MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, enc->width, enc->height);
                (void)MFSetAttributeRatio(in_type, MF_MT_FRAME_RATE, enc->fps, 1u);
                (void)MFSetAttributeRatio(in_type, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
                hr = mft->SetInputType(0, in_type, 0);
            }
        }
        safe_release(out_type);
        safe_release(in_type);

        if (SUCCEEDED(hr)) {
            (void)mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            (void)mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            enc->mf_activate = activates[i];
            enc->mf_activate->AddRef();
            enc->mf_mft = mft;
            enc->mf_evgen = evgen;
            enc->mf_codec_api = capi;
            enc->mf_dxgi_mgr = dxgi_mgr;
            enc->mf_dxgi_reset_token = reset_token;
            enc->mf_is_async = (is_async != 0u);
            enc->mf_use_d3d = use_d3d;
            enc->mf_stream_started = true;
            ok = true;
        } else {
            safe_release(capi);
            safe_release(evgen);
            safe_release(mft);
            safe_release(dxgi_mgr);
            (void)activates[i]->ShutdownObject();
        }
    }

    for (UINT32 i = 0u; i < count; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    return ok;
}

static bool mft_try_init(MdWinEncoder *enc) {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        return false;
    }
    enc->mf_started = true;

    bool ok = mft_try_activate_with_flags(
        enc, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER);
    if (!ok) {
        ok = mft_try_activate_with_flags(
            enc, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT |
                     MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER);
    }
    if (!ok) {
        mft_cleanup(enc);
        return false;
    }

    if (!enc->mf_use_d3d) {
        D3D11_TEXTURE2D_DESC st_desc{};
        st_desc.Width = enc->width;
        st_desc.Height = enc->height;
        st_desc.MipLevels = 1u;
        st_desc.ArraySize = 1u;
        st_desc.Format = DXGI_FORMAT_NV12;
        st_desc.SampleDesc.Count = 1u;
        st_desc.Usage = D3D11_USAGE_STAGING;
        st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(enc->device->CreateTexture2D(&st_desc, nullptr, &enc->mf_staging))) {
            mft_cleanup(enc);
            return false;
        }
    }

    enc->backend = MD_WIN_ENC_MFT;
    enc->preferred_dxgi_fmt = (uint32_t)DXGI_FORMAT_NV12;
    return true;
}

static void mft_emit_annexb_sample(MdWinEncoder *enc,
                                   IMFSample *sample,
                                   uint32_t frame_id,
                                   uint64_t pts_us,
                                   uint64_t capture_start_us) {
    IMFMediaBuffer *mbuf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&mbuf)) || mbuf == nullptr) {
        return;
    }

    BYTE *data = nullptr;
    DWORD cur_len = 0u;
    if (SUCCEEDED(mbuf->Lock(&data, nullptr, &cur_len)) && data != nullptr && cur_len > 0u) {
        UINT32 clean_pt = 0u;
        (void)sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_pt);
        bool is_kf = (clean_pt != 0u);
        bool has_param_sets = false;

        /* Scan Annex-B NALUs to detect keyframe & cache parameter sets (VPS/SPS/PPS). */
        size_t sc_len = 0u;
        size_t pos = find_annexb_start_code(data, (size_t)cur_len, 0u, &sc_len);
        std::vector<uint8_t> extracted_headers;
        while (pos < (size_t)cur_len && sc_len > 0u) {
            size_t nalu_start = pos + sc_len;
            size_t next_sc = 0u;
            size_t next_pos = find_annexb_start_code(data, (size_t)cur_len, nalu_start, &next_sc);
            if (next_pos > nalu_start) {
                uint8_t b0 = data[nalu_start];
                if (enc->codec == MD_CODEC_HEVC) {
                    uint8_t nt = (uint8_t)((b0 >> 1u) & 0x3Fu);
                    if (nt == 32u || nt == 33u || nt == 34u) {
                        has_param_sets = true;
                        extracted_headers.insert(extracted_headers.end(), data + pos, data + next_pos);
                    } else if (nt == 19u || nt == 20u || nt == 21u) {
                        is_kf = true;
                    }
                } else {
                    uint8_t nt = (uint8_t)(b0 & 0x1Fu);
                    if (nt == 7u || nt == 8u) {
                        has_param_sets = true;
                        extracted_headers.insert(extracted_headers.end(), data + pos, data + next_pos);
                    } else if (nt == 5u) {
                        is_kf = true;
                    }
                }
            }
            pos = next_pos;
            sc_len = next_sc;
        }
        if (!extracted_headers.empty()) {
            enc->mf_cached_headers = extracted_headers;
        }

        const uint8_t *emit_ptr = data;
        size_t emit_len = (size_t)cur_len;
        if (is_kf && !has_param_sets && !enc->mf_cached_headers.empty()) {
            enc->mf_out_scratch.clear();
            enc->mf_out_scratch.reserve(enc->mf_cached_headers.size() + emit_len);
            enc->mf_out_scratch.insert(enc->mf_out_scratch.end(),
                                       enc->mf_cached_headers.begin(),
                                       enc->mf_cached_headers.end());
            enc->mf_out_scratch.insert(enc->mf_out_scratch.end(), data, data + cur_len);
            emit_ptr = enc->mf_out_scratch.data();
            emit_len = enc->mf_out_scratch.size();
        }

        if (emit_len <= MD_MAX_VIDEO_FRAME_LEN) {
            if (is_kf) {
                enc->sent_first_keyframe = true;
            }
            uint64_t now_us = md_now_us();
            uint32_t elapsed_us = (now_us >= capture_start_us)
                                      ? (uint32_t)(now_us - capture_start_us)
                                      : 0u;
            if (enc->cb != nullptr) {
                enc->cb(enc->cb_ctx,
                        emit_ptr,
                        emit_len,
                        frame_id,
                        pts_us,
                        enc->codec,
                        enc->width,
                        enc->height,
                        is_kf,
                        elapsed_us);
            }
        }
        (void)mbuf->Unlock();
    }
    mbuf->Release();
}

static bool mft_drain_output_once(MdWinEncoder *enc,
                                  uint32_t frame_id,
                                  uint64_t pts_us,
                                  uint64_t capture_start_us,
                                  bool *out_got_sample) {
    *out_got_sample = false;

    MFT_OUTPUT_STREAM_INFO osi{};
    HRESULT hr = enc->mf_mft->GetOutputStreamInfo(0, &osi);
    if (FAILED(hr)) {
        return false;
    }

    bool mft_provides = ((osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                         MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0u);

    IMFSample *alloc_sample = nullptr;
    MFT_OUTPUT_DATA_BUFFER odb{};
    odb.dwStreamID = 0;

    if (!mft_provides) {
        if (FAILED(MFCreateSample(&alloc_sample)) || !alloc_sample) {
            return false;
        }
        DWORD buf_sz = (osi.cbSize > 0u) ? osi.cbSize : ((DWORD)enc->width * (DWORD)enc->height);
        IMFMediaBuffer *mb = nullptr;
        if (FAILED(MFCreateMemoryBuffer(buf_sz, &mb)) || !mb) {
            alloc_sample->Release();
            return false;
        }
        (void)alloc_sample->AddBuffer(mb);
        mb->Release();
        odb.pSample = alloc_sample;
    }

    DWORD status = 0u;
    hr = enc->mf_mft->ProcessOutput(0, 1, &odb, &status);
    if (odb.pEvents != nullptr) {
        odb.pEvents->Release();
        odb.pEvents = nullptr;
    }

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        safe_release(alloc_sample);
        IMFMediaType *new_type = nullptr;
        if (SUCCEEDED(enc->mf_mft->GetOutputAvailableType(0, 0, &new_type)) && new_type != nullptr) {
            (void)enc->mf_mft->SetOutputType(0, new_type, 0);
            new_type->Release();
        }
        return true;
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        safe_release(alloc_sample);
        return true;
    }
    if (FAILED(hr)) {
        safe_release(alloc_sample);
        return false;
    }

    if (odb.pSample != nullptr) {
        mft_emit_annexb_sample(enc, odb.pSample, frame_id, pts_us, capture_start_us);
        *out_got_sample = true;
        if (mft_provides) {
            odb.pSample->Release();
        }
    }
    safe_release(alloc_sample);
    return true;
}

static MdStatus mft_encode_texture(MdWinEncoder *enc,
                                   ID3D11Texture2D *tex,
                                   uint32_t frame_id,
                                   uint64_t pts_us,
                                   uint64_t capture_start_us,
                                   bool want_idr) {
    if (want_idr || !enc->sent_first_keyframe) {
        mft_set_u32_prop(enc->mf_codec_api, CODECAPI_AVEncVideoForceKeyFrame, 1u);
    }

    IMFSample *in_sample = nullptr;
    if (FAILED(MFCreateSample(&in_sample)) || !in_sample) {
        return MD_ERR_NOMEM;
    }

    IMFMediaBuffer *in_buf = nullptr;
    HRESULT hr = E_FAIL;
    if (enc->mf_use_d3d) {
        hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &in_buf);
        if (SUCCEEDED(hr) && in_buf != nullptr) {
            IMF2DBuffer *buf2d = nullptr;
            if (SUCCEEDED(in_buf->QueryInterface(__uuidof(IMF2DBuffer),
                                                 reinterpret_cast<void **>(&buf2d))) && buf2d) {
                DWORD len2d = 0u;
                if (SUCCEEDED(buf2d->GetContiguousLength(&len2d))) {
                    (void)in_buf->SetCurrentLength(len2d);
                }
                buf2d->Release();
            }
        }
    } else if (enc->mf_staging != nullptr) {
        enc->ctx->CopyResource(enc->mf_staging, tex);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = enc->ctx->Map(enc->mf_staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(hr)) {
            DWORD nv12_size = (DWORD)enc->width * (DWORD)enc->height * 3u / 2u;
            hr = MFCreateMemoryBuffer(nv12_size, &in_buf);
            if (SUCCEEDED(hr) && in_buf != nullptr) {
                BYTE *dst = nullptr;
                if (SUCCEEDED(in_buf->Lock(&dst, nullptr, nullptr)) && dst != nullptr) {
                    const uint8_t *src = reinterpret_cast<const uint8_t *>(mapped.pData);
                    for (uint32_t y = 0u; y < enc->height; ++y) {
                        std::memcpy(dst + (size_t)y * enc->width,
                                    src + (size_t)y * mapped.RowPitch,
                                    enc->width);
                    }
                    uint8_t *dst_uv = dst + (size_t)enc->width * enc->height;
                    const uint8_t *src_uv = src + (size_t)enc->height * mapped.RowPitch;
                    for (uint32_t y = 0u; y < enc->height / 2u; ++y) {
                        std::memcpy(dst_uv + (size_t)y * enc->width,
                                    src_uv + (size_t)y * mapped.RowPitch,
                                    enc->width);
                    }
                    (void)in_buf->Unlock();
                    (void)in_buf->SetCurrentLength(nv12_size);
                }
            }
            enc->ctx->Unmap(enc->mf_staging, 0);
        }
    }

    if (FAILED(hr) || !in_buf) {
        safe_release(in_buf);
        in_sample->Release();
        return MD_ERR_IO;
    }

    (void)in_sample->AddBuffer(in_buf);
    in_buf->Release();
    (void)in_sample->SetSampleTime((LONGLONG)(pts_us * 10ULL));
    (void)in_sample->SetSampleDuration((LONGLONG)(10000000ULL / (uint64_t)(enc->fps > 0u ? enc->fps : 60u)));

    if (enc->mf_is_async && enc->mf_evgen != nullptr) {
        /* Pump async MFT events until it requests input, submit sample, then drain output. */
        bool submitted = false;
        for (int iter = 0; iter < 16 && !submitted; ++iter) {
            IMFMediaEvent *ev = nullptr;
            hr = enc->mf_evgen->GetEvent(0, &ev);
            if (FAILED(hr) || !ev) {
                in_sample->Release();
                return MD_ERR_IO;
            }
            MediaEventType mt = MEUnknown;
            (void)ev->GetType(&mt);
            ev->Release();

            if (mt == METransformNeedInput) {
                hr = enc->mf_mft->ProcessInput(0, in_sample, 0);
                submitted = true;
            } else if (mt == METransformHaveOutput) {
                bool got = false;
                (void)mft_drain_output_once(enc, frame_id, pts_us, capture_start_us, &got);
            }
        }
        in_sample->Release();
        if (!submitted || FAILED(hr)) {
            return MD_ERR_IO;
        }

        /* Poll non-blocking (plus one blocking wait) for immediate output frame. */
        for (int iter = 0; iter < 8; ++iter) {
            IMFMediaEvent *ev = nullptr;
            DWORD flags = (iter == 0) ? 0u : MF_EVENT_FLAG_NO_WAIT;
            hr = enc->mf_evgen->GetEvent(flags, &ev);
            if (FAILED(hr) || !ev) {
                break;
            }
            MediaEventType mt = MEUnknown;
            (void)ev->GetType(&mt);
            ev->Release();
            if (mt == METransformHaveOutput) {
                bool got = false;
                (void)mft_drain_output_once(enc, frame_id, pts_us, capture_start_us, &got);
                if (got) break;
            } else if (mt == METransformNeedInput) {
                /* Encoder needs another frame before emitting first output; do not hang. */
                break;
            }
        }
        return MD_OK;
    }

    /* Synchronous MFT */
    hr = enc->mf_mft->ProcessInput(0, in_sample, 0);
    in_sample->Release();
    if (FAILED(hr)) {
        return MD_ERR_IO;
    }
    for (int iter = 0; iter < 4; ++iter) {
        bool got = false;
        if (!mft_drain_output_once(enc, frame_id, pts_us, capture_start_us, &got)) {
            return MD_ERR_IO;
        }
        if (!got) break;
    }
    return MD_OK;
}

/* =========================================================================
 * Public Internal Encoder API
 * ========================================================================= */

extern "C" {

MdStatus md_win_encoder_create_ex(ID3D11Device *device,
                                  ID3D11DeviceContext *ctx,
                                  MdVideoCodec codec,
                                  uint16_t width,
                                  uint16_t height,
                                  uint16_t fps,
                                  uint32_t bitrate_kbps,
                                  bool prefer_nvenc,
                                  bool chroma_444,
                                  MdEncodedFrameCallback cb,
                                  void *cb_ctx,
                                  MdWinEncoder **out_enc) {
    if (!device || !ctx || !cb || !out_enc) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    MdWinEncoder *enc = new (std::nothrow) MdWinEncoder();
    if (!enc) {
        return MD_ERR_NOMEM;
    }
    enc->codec = codec;
    enc->width = align_even_dim(width, 64u, 3840u);
    enc->height = align_even_dim(height, 64u, 2160u);
    enc->fps = clamp_fps(fps);
    enc->bitrate_kbps = clamp_bitrate_kbps(bitrate_kbps);
    enc->chroma_444 = (chroma_444 && codec == MD_CODEC_HEVC);
    enc->cb = cb;
    enc->cb_ctx = cb_ctx;
    enc->device = device;
    enc->ctx = ctx;
    enc->device->AddRef();
    enc->ctx->AddRef();
    enc->force_idr.store(true, std::memory_order_relaxed);
    enc->sent_first_keyframe = false;

    bool init_ok = false;
    if (prefer_nvenc) {
        init_ok = nvenc_try_init(enc);
    }
    if (!init_ok) {
        enc->chroma_444 = false;
        init_ok = mft_try_init(enc);
    }
    if (!init_ok) {
        safe_release(enc->ctx);
        safe_release(enc->device);
        delete enc;
        return MD_ERR_UNSUPPORTED;
    }

    *out_enc = enc;
    return MD_OK;
}

MdStatus md_win_encoder_create(ID3D11Device *device,
                               ID3D11DeviceContext *ctx,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint16_t fps,
                               uint32_t bitrate_kbps,
                               bool prefer_nvenc,
                               MdEncodedFrameCallback cb,
                               void *cb_ctx,
                               MdWinEncoder **out_enc) {
    return md_win_encoder_create_ex(device, ctx, codec, width, height, fps, bitrate_kbps,
                                    prefer_nvenc, false, cb, cb_ctx, out_enc);
}

uint32_t md_win_encoder_preferred_dxgi_format(const MdWinEncoder *enc) {
    return enc ? enc->preferred_dxgi_fmt : (uint32_t)DXGI_FORMAT_NV12;
}

bool md_win_encoder_is_chroma_444(const MdWinEncoder *enc) {
    return enc != nullptr && enc->chroma_444;
}

bool md_win_encoder_supports_bgra(const MdWinEncoder *enc) {
    return enc != nullptr && enc->backend == MD_WIN_ENC_NVENC;
}

MdWinEncoderBackend md_win_encoder_backend(const MdWinEncoder *enc) {
    return enc ? enc->backend : MD_WIN_ENC_NONE;
}

const char *md_win_encoder_backend_name(const MdWinEncoder *enc) {
    if (!enc) return "none";
    if (enc->backend == MD_WIN_ENC_NVENC) return "nvenc";
    if (enc->backend == MD_WIN_ENC_MFT) return "mft";
    return "none";
}

MdStatus md_win_encoder_encode_texture(MdWinEncoder *enc,
                                       ID3D11Texture2D *tex,
                                       uint32_t frame_id,
                                       uint64_t pts_us,
                                       uint64_t capture_start_us,
                                       bool force_keyframe) {
    if (!enc || !tex) {
        return MD_ERR_INVALID_ARG;
    }
    bool pending = enc->force_idr.exchange(false, std::memory_order_acq_rel);
    bool want_idr = force_keyframe || pending;
    uint32_t fid = (frame_id != 0u) ? frame_id : 1u;

    if (enc->backend == MD_WIN_ENC_NVENC) {
        return nvenc_encode_texture(enc, tex, fid, pts_us, capture_start_us, want_idr);
    }
    if (enc->backend == MD_WIN_ENC_MFT) {
        return mft_encode_texture(enc, tex, fid, pts_us, capture_start_us, want_idr);
    }
    return MD_ERR_UNSUPPORTED;
}

MdStatus md_win_encoder_force_keyframe(MdWinEncoder *enc) {
    if (!enc) {
        return MD_ERR_INVALID_ARG;
    }
    enc->force_idr.store(true, std::memory_order_release);
    return MD_OK;
}

MdStatus md_win_encoder_reconfigure(MdWinEncoder *enc, uint32_t bitrate_kbps, uint32_t fps) {
    if (!enc) {
        return MD_ERR_INVALID_ARG;
    }
    if (enc->backend == MD_WIN_ENC_NVENC) {
        return nvenc_reconfigure(enc, bitrate_kbps, fps);
    }
    if (enc->backend == MD_WIN_ENC_MFT) {
        if (bitrate_kbps > 0u) {
            enc->bitrate_kbps = clamp_bitrate_kbps(bitrate_kbps);
            mft_set_u32_prop(enc->mf_codec_api, CODECAPI_AVEncCommonMeanBitRate,
                             enc->bitrate_kbps * 1000u);
        }
        if (fps >= 10u && fps <= 144u) {
            enc->fps = clamp_fps(fps);
        }
        return MD_OK;
    }
    return MD_ERR_UNSUPPORTED;
}

void md_win_encoder_destroy(MdWinEncoder *enc) {
    if (!enc) {
        return;
    }
    if (enc->backend == MD_WIN_ENC_NVENC) {
        nvenc_cleanup(enc);
    } else if (enc->backend == MD_WIN_ENC_MFT) {
        mft_cleanup(enc);
    }
    safe_release(enc->ctx);
    safe_release(enc->device);
    delete enc;
}

} /* extern "C" */
