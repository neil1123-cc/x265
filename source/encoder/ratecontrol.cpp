/*****************************************************************************
 * Copyright (C) 2013-2020 MulticoreWare, Inc
 *
 * Authors: Sumalatha Polureddy <sumalatha@multicorewareinc.com>
 *          Aarthi Priya Thirumalai <aarthi@multicorewareinc.com>
 *          Xun Xu, PPLive Corporation <xunxu@pptv.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111, USA.
 *
 * This program is also available under a commercial proprietary license.
 * For more information, contact us at license @ x265.com.
 *****************************************************************************/

#if _MSC_VER
#pragma warning(disable: 4127) // conditional expression is constant, yes I know
#endif

#include "common.h"
#include "param.h"
#include "frame.h"
#include "framedata.h"
#include "picyuv.h"

#include "encoder.h"
#include "frameencoder.h"
#include "slicetype.h"
#include "ratecontrol.h"
#include "sei.h"
#include <algorithm>
#include <cerrno>
#include <new>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define BR_SHIFT  6
#define CPB_SHIFT 4

using namespace X265_NS;

/* Amortize the partial cost of I frames over the next N frames */

const int RateControl::s_slidingWindowFrames = 20;
const char *RateControl::s_defaultStatFileName = "x265_2pass.log";

namespace {
namespace fs = std::filesystem;

static fs::path statsAbsolutePath(const char* filename, std::error_code& error)
{
#ifdef _WIN32
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, nullptr, 0))
    {
        error = std::make_error_code(std::errc::illegal_byte_sequence);
        return {};
    }
#endif
    const fs::path path = fs::u8path(filename);
    return path.is_absolute() ? path : fs::absolute(path, error);
}

#ifdef _WIN32
static fs::path statsIoPath(const fs::path& path)
{
    const auto& name = path.native();
    if (name.size() < MAX_PATH - 12 || !path.is_absolute() ||
        name.compare(0, 4, LR"(\\?\)") == 0 || name.compare(0, 4, LR"(\\.\)") == 0)
        return path;
    const auto full = path.lexically_normal().make_preferred().native();
    if (full.compare(0, 2, LR"(\\)") == 0)
        return LR"(\\?\UNC\)" + full.substr(2);
    return LR"(\\?\)" + full;
}
#else
static const fs::path& statsIoPath(const fs::path& path)
{
    return path;
}
#endif

static FILE* openCutreeStats(const fs::path& path)
{
#ifdef _WIN32
    std::error_code error;
    if (!fs::is_regular_file(statsIoPath(path), error))
        return nullptr;
    const auto name = statsIoPath(path).u8string();
    return x265_fopen(reinterpret_cast<const char*>(name.c_str()), "rb");
#else
    // A special file substituted for the sidecar must not block opening pass 2.
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return nullptr;
    struct stat status;
    FILE* file = nullptr;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode))
        file = fdopen(fd, "rb");
    if (!file)
        close(fd);
    return file;
#endif
}

static fs::path makeStatsDirectory(const fs::path& parent, const char* type, std::error_code& error)
{
    const std::string prefix = std::string(type) + std::to_string(x265_mdate()) + "-";
    for (int attempt = 0; attempt < 64; attempt++)
    {
        fs::path candidate = statsIoPath(parent / (prefix + std::to_string(attempt)));
        if (fs::create_directory(candidate, error))
            return candidate;
        if (error && error != std::errc::file_exists)
            return {};
    }
    error = std::make_error_code(std::errc::file_exists);
    return {};
}

static bool parseRateControlIntToken(const char* token, int& value);
static bool parseRateControlDoubleToken(const char* token, double& value);

static bool parseFirstPassOptionValue(const char* p, const char* opt, int& value)
{
    if (!p || !opt)
        return false;

    size_t optLength = std::strlen(opt);
    if (std::strncmp(p, opt, optLength) || p[optLength] != '=')
        return false;

    const char* cursor = p + optLength + 1;
    const char* end = cursor;
    while (*end && *end != ' ')
        end++;

    size_t tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 16)
        return false;

    char token[16];
    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    return parseRateControlIntToken(token, value) && (*end == ' ' || *end == '\0');
}

static bool parseStatsIntValue(const char* p, const char* prefix, int& value)
{
    if (!p || !prefix)
        return false;

    size_t prefixLength = std::strlen(prefix);
    if (std::strncmp(p, prefix, prefixLength))
        return false;

    const char* cursor = p + prefixLength;
    const char* end = cursor;
    while (*end && *end != ' ')
        end++;

    size_t tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 16)
        return false;

    char token[16];
    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    return parseRateControlIntToken(token, value) && (*end == ' ' || *end == '\0');
}

static bool parseStatsUintPair(const char* p, const char* prefix, char separator, uint32_t& first, uint32_t& second)
{
    if (!p || !prefix)
        return false;

    size_t prefixLength = std::strlen(prefix);
    if (std::strncmp(p, prefix, prefixLength))
        return false;

    const char* cursor = p + prefixLength;
    if (*cursor == '-')
        return false;
    errno = 0;
    char* end = nullptr;
    unsigned long parsedFirst = std::strtoul(cursor, &end, 10);
    if (errno == ERANGE || end == cursor || parsedFirst > UINT_MAX || *end != separator)
        return false;

    cursor = end + 1;
    if (*cursor == '-')
        return false;
    errno = 0;
    unsigned long parsedSecond = std::strtoul(cursor, &end, 10);
    if (errno == ERANGE || end == cursor || parsedSecond > UINT_MAX || (*end != ' ' && *end != '\0'))
        return false;

    first = (uint32_t)parsedFirst;
    second = (uint32_t)parsedSecond;
    return true;
}

static bool parseStatsOptionalIntValue(const char* opts, const char* prefix, int& value)
{
    const char* p = opts ? std::strstr(opts, prefix) : nullptr;
    return p && parseStatsIntValue(p, prefix, value);
}

static bool parseStatsOptionalUintValue(const char* opts, const char* prefix, uint32_t& value)
{
    if (!opts || !prefix)
        return false;

    const char* p = std::strstr(opts, prefix);
    if (!p)
        return false;

    int parsed = 0;
    if (!parseStatsIntValue(p, prefix, parsed) || parsed < 0)
        return false;

    value = (uint32_t)parsed;
    return true;
}

static bool validateStatsRpsCounts(int numberOfPictures, int numberOfNegativePictures, int numberOfPositivePictures)
{
    return numberOfPictures >= 0
        && numberOfPictures <= MAX_NUM_REF_PICS
        && numberOfNegativePictures >= 0
        && numberOfNegativePictures <= numberOfPictures
        && numberOfPositivePictures >= 0
        && numberOfPositivePictures == numberOfPictures - numberOfNegativePictures;
}

#define CMP_OPT_FIRST_PASS(opt, param_val)\
{\
    bErr = 0;\
    p = strstr(opts, opt "=");\
    char* q = strstr(opts, "no-" opt " ");\
    bool bParsedFirstPassValue = false;\
    if (p)\
    {\
        bParsedFirstPassValue = parseFirstPassOptionValue(p, opt, i);\
        if (!bParsedFirstPassValue || param_val != i)\
            bErr = 1;\
    }\
    else if (!param_val && !q && !p)\
        bErr = 1;\
    else if (param_val && (q || !strstr(opts, opt)))\
        bErr = 1;\
    if (bErr)\
    {\
        if (p && !bParsedFirstPassValue)\
            x265_log(m_param, X265_LOG_ERROR, opt " specified in stats file not valid\n");\
        else\
            x265_log(m_param, X265_LOG_ERROR, "different " opt " setting than first pass (%d vs %d)\n", param_val, i);\
        return false;\
    }\
}

static bool parseStatsPrefix(const char* p, int& frameNumber, int& encodeOrder, int& consumedPrefix)
{
    if (!p)
        return false;

    const char* cursor = p;
    while (*cursor == ' ' || *cursor == '\r' || *cursor == '\n')
        cursor++;

    if (std::strncmp(cursor, "in:", 3))
        return false;

    cursor += 3;
    const char* end = cursor;
    while (*end && *end != ' ')
        end++;

    size_t tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 16 || std::strncmp(end, " out:", 5))
        return false;

    char token[16];
    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    if (!parseRateControlIntToken(token, frameNumber))
        return false;

    cursor = end + 5;
    end = cursor;
    while (*end && *end != ' ')
        end++;

    tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 16 || *end != ' ')
        return false;

    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    if (!parseRateControlIntToken(token, encodeOrder))
        return false;

    consumedPrefix = (int)(end - p);
    return consumedPrefix > 0;
}

static bool parseStatsLineLabel(const char*& cursor, const char* label)
{
    if (!cursor || !label)
        return false;

    size_t labelLength = std::strlen(label);
    if (std::strncmp(cursor, label, labelLength))
        return false;

    cursor += labelLength;
    return true;
}

static bool parseStatsLineCharValue(const char*& cursor, const char* label, char& value)
{
    if (!parseStatsLineLabel(cursor, label) || *cursor == '\0')
        return false;

    value = *cursor++;
    return *cursor == ' ' || *cursor == '\0';
}

static bool parseStatsLineIntValue(const char*& cursor, const char* label, int& value)
{
    if (!parseStatsLineLabel(cursor, label))
        return false;

    const char* end = cursor;
    while (*end && *end != ' ')
        end++;

    size_t tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 16)
        return false;

    char token[16];
    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    if (!parseRateControlIntToken(token, value))
        return false;

    cursor = end;
    return true;
}

static bool parseStatsLineDoubleValue(const char*& cursor, const char* label, double& value)
{
    if (!parseStatsLineLabel(cursor, label))
        return false;

    const char* end = cursor;
    while (*end && *end != ' ')
        end++;

    size_t tokenLength = (size_t)(end - cursor);
    if (!tokenLength || tokenLength >= 64)
        return false;

    char token[64];
    std::memcpy(token, cursor, tokenLength);
    token[tokenLength] = '\0';
    if (!parseRateControlDoubleToken(token, value))
        return false;

    cursor = end;
    return true;
}

static bool parseStatsLineTokenValue(const char*& cursor, const char* label, char* value, size_t valueSize)
{
    if (!value || valueSize < 2 || !parseStatsLineLabel(cursor, label))
        return false;

    const char* start = cursor;
    while (*cursor && *cursor != ' ')
        cursor++;

    size_t tokenLength = (size_t)(cursor - start);
    if (!tokenLength || tokenLength >= valueSize)
        return false;

    std::memcpy(value, start, tokenLength);
    value[tokenLength] = '\0';
    return *cursor == ' ' || *cursor == '\0';
}

static bool parseRateControlIntToken(const char* token, int& value)
{
    bool bError = false;
    int parsedValue = x265_atoi(token, bError);
    if (bError)
        return false;

    value = parsedValue;
    return true;
}

static bool parseRateControlDoubleToken(const char* token, double& value)
{
    if (!token || !token[0])
        return false;

    errno = 0;
    char* end = nullptr;
    double parsed = std::strtod(token, &end);
    if (errno == ERANGE || !end || *end != '\0' || end == token || !std::isfinite(parsed))
        return false;

    value = parsed;
    return true;
}

static bool parseStatsLineEnd(const char*& cursor)
{
    while (*cursor == ' ')
        cursor++;

    return *cursor == '\0';
}

static bool parseStatsLineFields(const char* p, char& picType, double& qpRc, double& qpAq, double& qNoVbv,
                                 double& qRceq, int& coeffBits, int& mvBits, int& miscBits,
                                 double& iCuCount, double& pCuCount, double& skipCuCount, int& scenecut)
{
    const char* cursor = p;
    return parseStatsLineCharValue(cursor, " type:", picType)
        && parseStatsLineDoubleValue(cursor, " q:", qpRc)
        && parseStatsLineDoubleValue(cursor, " q-aq:", qpAq)
        && parseStatsLineDoubleValue(cursor, " q-noVbv:", qNoVbv)
        && parseStatsLineDoubleValue(cursor, " q-Rceq:", qRceq)
        && parseStatsLineIntValue(cursor, " tex:", coeffBits)
        && parseStatsLineIntValue(cursor, " mv:", mvBits)
        && parseStatsLineIntValue(cursor, " misc:", miscBits)
        && parseStatsLineDoubleValue(cursor, " icu:", iCuCount)
        && parseStatsLineDoubleValue(cursor, " pcu:", pCuCount)
        && parseStatsLineDoubleValue(cursor, " scu:", skipCuCount)
        && parseStatsLineIntValue(cursor, " sc:", scenecut)
        && parseStatsLineEnd(cursor);
}

static bool parseStatsLineFields(const char* p, char& picType, double& qpRc, double& qpAq, double& qNoVbv,
                                 double& qRceq, int& coeffBits, int& mvBits, int& miscBits,
                                 double& iCuCount, double& pCuCount, double& skipCuCount,
                                 int& numberOfPictures, int& numberOfNegativePictures,
                                 int& numberOfPositivePictures, char* deltaPOC, size_t deltaPOCSize,
                                 char* bUsed, size_t bUsedSize)
{
    const char* cursor = p;
    return parseStatsLineCharValue(cursor, " type:", picType)
        && parseStatsLineDoubleValue(cursor, " q:", qpRc)
        && parseStatsLineDoubleValue(cursor, " q-aq:", qpAq)
        && parseStatsLineDoubleValue(cursor, " q-noVbv:", qNoVbv)
        && parseStatsLineDoubleValue(cursor, " q-Rceq:", qRceq)
        && parseStatsLineIntValue(cursor, " tex:", coeffBits)
        && parseStatsLineIntValue(cursor, " mv:", mvBits)
        && parseStatsLineIntValue(cursor, " misc:", miscBits)
        && parseStatsLineDoubleValue(cursor, " icu:", iCuCount)
        && parseStatsLineDoubleValue(cursor, " pcu:", pCuCount)
        && parseStatsLineDoubleValue(cursor, " scu:", skipCuCount)
        && parseStatsLineIntValue(cursor, " nump:", numberOfPictures)
        && parseStatsLineIntValue(cursor, " numnegp:", numberOfNegativePictures)
        && parseStatsLineIntValue(cursor, " numposp:", numberOfPositivePictures)
        && validateStatsRpsCounts(numberOfPictures, numberOfNegativePictures, numberOfPositivePictures)
        && parseStatsLineTokenValue(cursor, " deltapoc:", deltaPOC, deltaPOCSize)
        && parseStatsLineTokenValue(cursor, " bused:", bUsed, bUsedSize)
        && parseStatsLineEnd(cursor);
}

inline int calcScale(uint32_t x)
{
    static uint8_t lut[16] = {4, 0, 1, 0, 2, 0, 1, 0, 3, 0, 1, 0, 2, 0, 1, 0};
    int y, z = (((x & 0xffff) - 1) >> 27) & 16;
    x >>= z;
    z += y = (((x & 0xff) - 1) >> 28) & 8;
    x >>= y;
    z += y = (((x & 0xf) - 1) >> 29) & 4;
    x >>= y;
    return z + lut[x&0xf];
}

inline int calcLength(uint32_t x)
{
    static uint8_t lut[16] = {4, 3, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    int y, z = (((x >> 16) - 1) >> 27) & 16;
    x >>= z ^ 16;
    z += y = ((x - 0x100) >> 28) & 8;
    x >>= y ^ 8;
    z += y = ((x - 0x10) >> 29) & 4;
    x >>= y ^ 4;
    return z + lut[x];
}

inline int calcAmortizedResidualCost(int64_t bits, double fraction, int frames)
{
    if (frames <= 0 || !std::isfinite(fraction))
        return 0;

    return (int)((bits * fraction) / frames);
}

inline double qScale2bits(RateControlEntry *rce, double qScale)
{
    if (qScale < 0.1)
        qScale = 0.1;
    return (rce->coeffBits + .1) * std::pow(rce->qScale / qScale, 1.1)
           + rce->mvBits * std::pow(X265_MAX(rce->qScale, 1) / X265_MAX(qScale, 1), 0.5)
           + rce->miscBits;
}

inline void copyRceData(RateControlEntry* rce, RateControlEntry* rce2Pass)
{
    rce->coeffBits = rce2Pass->coeffBits;
    rce->mvBits = rce2Pass->mvBits;
    rce->miscBits = rce2Pass->miscBits;
    rce->iCuCount = rce2Pass->iCuCount;
    rce->pCuCount = rce2Pass->pCuCount;
    rce->skipCuCount = rce2Pass->skipCuCount;
    rce->keptAsRef = rce2Pass->keptAsRef;
    rce->qScale = rce2Pass->qScale;
    rce->newQScale = rce2Pass->newQScale;
    rce->expectedBits = rce2Pass->expectedBits;
    rce->expectedVbv = rce2Pass->expectedVbv;
    rce->blurredComplexity = rce2Pass->blurredComplexity;
    rce->sliceType = rce2Pass->sliceType;
    rce->qpNoVbv = rce2Pass->qpNoVbv;
    rce->newQp = rce2Pass->newQp;
    rce->qRceq = rce2Pass->qRceq;
}

}  // end anonymous namespace
/* Returns the zone for the current frame */
x265_zone* RateControl::getZone()
{
    for (int i = m_param->rc.zoneCount - 1; i >= 0; i--)
    {
        x265_zone *z = &m_param->rc.zones[i];
        if (m_framesDone + 1 >= z->startFrame && m_framesDone < z->endFrame)
            return z;
    }
    return nullptr;
}

RateControl::RateControl(x265_param& p, Encoder *top)
    : m_baseParam(&p)
    , m_frameNumThreads(p.frameNumThreads)
    , m_staticZonefile(p.bResetZoneConfig && p.rc.zonefileCount)
{
    m_param = &p;
    m_top = top;
    int lowresCuWidth = ((m_param->sourceWidth / 2) + X265_LOWRES_CU_SIZE - 1) >> X265_LOWRES_CU_BITS;
    int lowresCuHeight = ((m_param->sourceHeight / 2) + X265_LOWRES_CU_SIZE - 1) >> X265_LOWRES_CU_BITS;
    m_ncu = lowresCuWidth * lowresCuHeight;

    /* Kyouko mod note: m_qCompress vs m_param->rc.qCompress
     *
     * m_qCompress (member variable):
     *   - Used for rateFactorConstant, cplxrSum, lastQScaleFor initialization
     *   - When cuTree is enabled without hevcAq, forced to 1 (effectively disabling
     *     qCompress effect in these calculations, letting cuTree handle complexity)
     *
     * m_param->rc.qCompress (original parameter):
     *   - Used in getQScale() for qScale calculation
     *   - Used for mbtree_offset calculation
     *   - Always preserves user's qcomp value (default 0.6)
     *
     * Rationale: cuTree uses frame duration for qScale estimation, so m_qCompress=1
     * disables the complexity-based curve compression that would otherwise interfere.
     * However, qCompress still affects the mbtree_offset and other calculations.
     */
    m_qCompress = (m_param->rc.cuTree && !m_param->rc.hevcAq) ? 1 : m_param->rc.qCompress;

    // validate for param->rc, maybe it is need to add a function like x265_parameters_valiate()
    m_zoneBufferIdx = 0;
    m_residualFrames = 0;
    m_partialResidualFrames = 0;
    m_residualCost = 0;
    m_partialResidualCost = 0;
    m_rateFactorMaxIncrement = 0;
    m_rateFactorMaxDecrement = 0;
    m_fps = (double)m_param->fpsNum / m_param->fpsDenom;
    m_startEndOrder.set(0);
    m_bTerminated.store(false);
    m_finalFrameCount.set(0);
    m_numEntries = 0;
    m_isSceneTransition = false;
    m_lastPredictorReset = 0;
    m_avgPFrameQp = 0;
    m_isFirstMiniGop = false;
    m_lastScenecut = -1;
    m_lastScenecutAwareIFrame = -1;
    m_totalFrames = -1;
    if (m_param->rc.rateControlMode == X265_RC_CRF)
    {
        m_param->rc.qp = (int)m_param->rc.rfConstant;
        m_param->rc.bitrate = 0;

        double baseCplx = m_ncu * (m_param->bframes ? 120 : 80);
        double mbtree_offset = m_param->rc.cuTree ? (1.0 - m_param->rc.qCompress) * 13.5 : 0;
        m_rateFactorConstant = std::pow(baseCplx, 1 - m_qCompress) /
            x265_qp2qScale(m_param->rc.rfConstant + mbtree_offset);
        if (m_param->rc.rfConstantMax)
        {
            m_rateFactorMaxIncrement = m_param->rc.rfConstantMax - m_param->rc.rfConstant;
            if (m_rateFactorMaxIncrement <= 0)
            {
                x265_log(m_param, X265_LOG_WARNING, "CRF max must be greater than CRF\n");
                m_rateFactorMaxIncrement = 0;
            }
        }
        if (m_param->rc.rfConstantMin)
            m_rateFactorMaxDecrement = m_param->rc.rfConstant - m_param->rc.rfConstantMin;
    }
    m_isAbr = m_param->rc.rateControlMode != X265_RC_CQP && !m_param->rc.bStatRead;
    m_2pass = m_param->rc.rateControlMode != X265_RC_CQP && m_param->rc.bStatRead;
    m_bitrate = m_param->rc.bitrate * 1000;
    m_frameDuration = (double)m_param->fpsDenom / m_param->fpsNum;
    m_qp = m_param->rc.qp;
    m_lastRceq = 1; /* handles the cmplxrsum when the previous frame cost is zero */
    m_shortTermCplxSum = 0;
    m_shortTermCplxCount = 0;
    m_lastNonBPictType = I_SLICE;
    m_isAbrReset = false;
    m_lastAbrResetPoc = -1;
    m_statFileOut = nullptr;
    m_cutreeStatFileOut = m_cutreeStatFileIn = nullptr;
    m_rce2Pass = nullptr;
    m_encOrder = nullptr;
    m_lastBsliceSatdCost = 0;
    m_movingAvgSum = 0.0;
    m_isNextGop = false;
    m_relativeComplexity = nullptr;

    // vbv initialization
    m_param->rc.vbvBufferSize = x265_clip3(0, 2000000, m_param->rc.vbvBufferSize);
    m_param->rc.vbvMaxBitrate = x265_clip3(0, 2000000, m_param->rc.vbvMaxBitrate);
    m_param->rc.vbvBufferInit = x265_clip3(0.0, 2000000.0, m_param->rc.vbvBufferInit);
    m_param->vbvBufferEnd = x265_clip3(0.0, 2000000.0, m_param->vbvBufferEnd);
    m_initVbv = false;
    m_singleFrameVbv = 0;
    m_rateTolerance = 1.0;
    m_encodedSegmentBits = 0;
    m_segDur = 0;
    m_sbrcKeyint = m_param->keyframeMax;
    m_sbrcZoneCount = m_param->bEnableSBRC && m_param->bResetZoneConfig ? m_param->rc.zonefileCount : 0;
    m_sbrcSegmentStart = -1;
    m_sbrcSegmentFrames = 0;

    if (m_param->rc.vbvBufferSize)
    {
        if (m_param->rc.rateControlMode == X265_RC_CQP)
        {
            x265_log(m_param, X265_LOG_WARNING, "VBV is incompatible with constant QP, ignored.\n");
            m_param->rc.vbvBufferSize = 0;
            m_param->rc.vbvMaxBitrate = 0;
        }
        else if (m_param->rc.vbvMaxBitrate == 0)
        {
            if (m_param->rc.rateControlMode == X265_RC_ABR)
            {
                x265_log(m_param, X265_LOG_WARNING, "VBV maxrate unspecified, assuming CBR\n");
                m_param->rc.vbvMaxBitrate = m_param->rc.bitrate;
            }
            else
            {
                x265_log(m_param, X265_LOG_WARNING, "VBV bufsize set but maxrate unspecified, ignored\n");
                m_param->rc.vbvBufferSize = 0;
            }
        }
        else if (m_param->rc.vbvMaxBitrate < m_param->rc.bitrate &&
                 m_param->rc.rateControlMode == X265_RC_ABR)
        {
            x265_log(m_param, X265_LOG_WARNING, "max bitrate less than average bitrate, assuming CBR\n");
            m_param->rc.bitrate = m_param->rc.vbvMaxBitrate;
        }
    }
    else if (m_param->rc.vbvMaxBitrate)
    {
        x265_log(m_param, X265_LOG_WARNING, "VBV maxrate specified, but no bufsize, ignored\n");
        m_param->rc.vbvMaxBitrate = 0;
    }
    m_isVbv = m_param->rc.vbvMaxBitrate > 0 && m_param->rc.vbvBufferSize > 0;
    if (m_param->vbvBufferEnd && !m_isVbv)
    {
        x265_log(m_param, X265_LOG_WARNING, "vbv-end requires VBV parameters, ignored\n");
        m_param->vbvBufferEnd = 0;
    }
    if (m_param->bEmitHRDSEI && !m_isVbv)
    {
        x265_log(m_param, X265_LOG_WARNING, "NAL HRD parameters require VBV parameters, ignored\n");
        m_param->bEmitHRDSEI = 0;
    }
    m_isCbr = m_param->rc.rateControlMode == X265_RC_ABR && m_isVbv && m_param->rc.vbvMaxBitrate <= m_param->rc.bitrate;
    if (m_param->rc.bStrictCbr && !m_isCbr)
    {
        x265_log(m_param, X265_LOG_WARNING, "strict CBR set without CBR mode, ignored\n");
        m_param->rc.bStrictCbr = 0;
    }
    if(m_param->rc.bStrictCbr)
        m_rateTolerance = 0.7;

    m_bframeBits = 0;
    m_leadingNoBSatd = 0;
    m_ipOffset = 6.0 * X265_LOG2(m_param->rc.ipFactor);
    m_pbOffset = 6.0 * X265_LOG2(m_param->rc.pbFactor);

    for (int i = 0; i < QP_MAX_MAX; i++)
        m_qpToEncodedBits[i] = 0;

    /* Adjust the first frame in order to stabilize the quality level compared to the rest */
#define ABR_INIT_QP_MIN (24)
#define ABR_INIT_QP_MAX (37)
#define ABR_INIT_QP_GRAIN_MAX (33)
#define ABR_SCENECUT_INIT_QP_MIN (12)
#define CRF_INIT_QP (int)m_param->rc.rfConstant
    for (int i = 0; i < 3; i++)
    {
        m_lastQScaleFor[i] = x265_qp2qScale(m_param->rc.rateControlMode == X265_RC_CRF ? CRF_INIT_QP : ABR_INIT_QP_MIN);
        m_lmin[i] = x265_qp2qScale(m_param->rc.qpMin);
        m_lmax[i] = x265_qp2qScale(m_param->rc.qpMax);
    }

    if (m_param->rc.rateControlMode == X265_RC_CQP)
    {
        if (m_qp && !m_param->bLossless)
        {
            m_qpConstant[P_SLICE] = m_qp;
            m_qpConstant[I_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_qp - m_ipOffset + 0.5));
            m_qpConstant[B_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_qp + m_pbOffset + 0.5));
        }
        else
        {
            m_qpConstant[P_SLICE] = m_qpConstant[I_SLICE] = m_qpConstant[B_SLICE] = m_qp;
        }
    }

    m_bRcReConfig = false;

    /* qpstep - value set as encoder specific */
    m_lstep = std::pow(2, m_param->rc.qpStep / 6.0);

    for (int i = 0; i < 2; i++)
        m_cuTreeStats.qpBuffer[i] = nullptr;
}

void RateControl::mapCutreeStats()
{
    // The completed sidecar identifies the generation and keeps the file fallback on the same handle.
#ifdef _WIN32
    const HANDLE file = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(m_cutreeStatFileIn)));
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || uint64_t(size.QuadPart) > PTRDIFF_MAX)
        return;
    const size_t bytes = size_t(size.QuadPart);
    const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping)
        return;
    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, bytes);
    CloseHandle(mapping);
    if (!view)
        return;
#else
    const int file = fileno(m_cutreeStatFileIn);
    struct stat status;
    if (fstat(file, &status) != 0 || status.st_size <= 0 || uint64_t(status.st_size) > PTRDIFF_MAX)
        return;
    const size_t bytes = size_t(status.st_size);
    const void* view = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, file, 0);
    if (view == MAP_FAILED)
        return;
#endif
    m_cutreeMapped = static_cast<const uint8_t*>(view);
    m_cutreeMappedSize = bytes;
    m_cutreeMappedOffset = 0;
}

void RateControl::unmapCutreeStats()
{
    if (!m_cutreeMapped)
        return;
#ifdef _WIN32
    UnmapViewOfFile(m_cutreeMapped);
#else
    munmap(const_cast<uint8_t*>(m_cutreeMapped), m_cutreeMappedSize);
#endif
    m_cutreeMapped = nullptr;
    m_cutreeMappedSize = 0;
    m_cutreeMappedOffset = 0;
}

void RateControl::initVBV(const SPS& sps)
{
    /* We don't support changing the ABR bitrate right now,
 * so if the stream starts as CBR, keep it CBR. */
    if (m_param->rc.vbvBufferSize < (int)(m_param->rc.vbvMaxBitrate / m_fps))
    {
        m_param->rc.vbvBufferSize = (int)(m_param->rc.vbvMaxBitrate / m_fps);
        x265_log(m_param, X265_LOG_WARNING, "VBV buffer size cannot be smaller than one frame, using %d kbit\n",
            m_param->rc.vbvBufferSize);
    }
    int vbvBufferSize = m_param->rc.vbvBufferSize * 1000;
    int vbvMaxBitrate = m_param->rc.vbvMaxBitrate * 1000;

    if (m_param->bEmitHRDSEI && !m_param->decoderVbvMaxRate)
    {
        const HRDInfo* hrd = &sps.vuiParameters.hrdParameters;
        vbvBufferSize = hrd->cpbSizeValue << (hrd->cpbSizeScale + CPB_SHIFT);
        vbvMaxBitrate = hrd->bitRateValue << (hrd->bitRateScale + BR_SHIFT);
    }
    m_bufferRate = vbvMaxBitrate / m_fps;
    m_vbvMaxRate = vbvMaxBitrate;
    m_bufferSize = vbvBufferSize;
    m_singleFrameVbv = m_bufferRate * 1.1 > m_bufferSize;

    if (m_param->rc.vbvBufferInit > 1.)
        m_param->rc.vbvBufferInit = x265_clip3(0.0, 1.0, m_param->rc.vbvBufferInit / m_param->rc.vbvBufferSize);
    if (m_param->vbvBufferEnd > 1.)
        m_param->vbvBufferEnd = x265_clip3(0.0, 1.0, m_param->vbvBufferEnd / m_param->rc.vbvBufferSize);
    if (m_param->vbvEndFrameAdjust > 1.)
        m_param->vbvEndFrameAdjust = x265_clip3(0.0, 1.0, m_param->vbvEndFrameAdjust);
    m_param->rc.vbvBufferInit = x265_clip3(0.0, 1.0, X265_MAX(m_param->rc.vbvBufferInit, m_bufferRate / m_bufferSize));
    m_bufferFillFinal = m_bufferSize * m_param->rc.vbvBufferInit;
    m_bufferFillActual = double(m_bufferFillFinal);
    m_bufferExcess = 0;
    m_minBufferFill = m_param->minVbvFullness / 100;
    m_maxBufferFill = 1 - (m_param->maxVbvFullness / 100);
    m_initVbv = true;
}

bool RateControl::init(const SPS& sps)
{
    if (m_sbrcZoneCount && !m_sbrcZoneStarts)
    {
        m_sbrcZoneStarts.reset(new (std::nothrow) int[m_sbrcZoneCount]);
        if (!m_sbrcZoneStarts)
        {
            x265_log(m_param, X265_LOG_ERROR, "failed to allocate SBRC zone boundaries\n");
            return false;
        }
        for (int i = 0; i < m_sbrcZoneCount; i++)
        {
            const x265_zone& zone = m_param->rc.zones[i];
            const int64_t effectiveStart = int64_t(zone.startFrame) + (zone.startFrame ? zone.zoneParam->radl : 0);
            m_sbrcZoneStarts[i] = int(X265_MIN(effectiveStart, INT_MAX));
        }
    }

    if (m_isVbv && !m_initVbv)
        initVBV(sps);

    if (!m_param->bResetZoneConfig && (m_relativeComplexity == nullptr))
    {
        m_relativeComplexity = X265_MALLOC(double, m_param->reconfigWindowSize);
        if (m_relativeComplexity == nullptr)
        {
            x265_log(m_param, X265_LOG_ERROR, "Failed to allocate memory for m_relativeComplexity\n");
            return false;
        }
    }

    m_totalBits = 0;
    m_encodedBits = 0;
    m_framesDone = 0;
    reset();
    return initStats(sps);
}

void RateControl::reset()
{
    if (!m_2pass)
    {
        m_totalBits = 0;
        m_encodedBits = 0;
        m_framesDone = 0;
    }
    m_residualCost = 0;
    m_partialResidualCost = 0;
    m_amortizeFraction = 0.85;
    m_amortizeFrames = 75;
    m_bRcReConfig = false;
    if (m_param->totalFrames && m_param->totalFrames <= 2 * m_fps && m_param->rc.bStrictCbr) /* Strict CBR segment encode */
    {
        m_amortizeFraction = 0.85;
        m_amortizeFrames = m_param->totalFrames / 2;
    }

    for (int i = 0; i < s_slidingWindowFrames; i++)
    {
        m_satdCostWindow[i] = 0;
        m_encodedBitsWindow[i] = 0;
    }
    m_sliderPos = 0;
    m_isPatternPresent = false;
    m_numBframesInPattern = 0;

    m_isGrainEnabled = false;
    if(m_param->rc.bEnableGrain) // tune for grainy content OR equal p-b frame sizes
        m_isGrainEnabled = true;
    for (int i = 0; i < 3; i++)
        m_lastQScaleFor[i] = x265_qp2qScale(m_param->rc.rateControlMode == X265_RC_CRF ? CRF_INIT_QP : ABR_INIT_QP_MIN);
    m_avgPFrameQp = 0 ;

    /* 720p videos seem to be a good cutoff for cplxrSum */
    double tuneCplxFactor = (m_ncu > 3600 && m_param->rc.cuTree && !m_param->rc.hevcAq) ? 2.5 : m_param->rc.hevcAq ? 1.5 : m_isGrainEnabled ? 1.9 : 1.0;

    /* estimated ratio that produces a reasonable QP for the first I-frame */
    m_cplxrSum = .01 * std::pow(7.0e5, m_qCompress) * std::pow(m_ncu, 0.5) * tuneCplxFactor;
    m_wantedBitsWindow = m_bitrate * m_frameDuration;
    m_accumPNorm = .01;
    m_accumPQp = (m_param->rc.rateControlMode == X265_RC_CRF ? CRF_INIT_QP : ABR_INIT_QP_MIN) * m_accumPNorm;

    /* Frame Predictors used in vbv */
    initFramePredictors();
}

bool RateControl::initStats(const SPS& sps)
{
    if (m_param->rc.bStatWrite || m_param->rc.bStatRead)
    {
        /* If the user hasn't defined the stat filename, use the default value */
        const char *fileName = m_param->rc.statFileName;
        if (!std::strlen(fileName))
            fileName = s_defaultStatFileName;
        std::error_code pathError;
        const auto statsPath = statsAbsolutePath(fileName, pathError);
        if (pathError)
        {
            x265_log_file(m_param, X265_LOG_ERROR, "can't resolve stats file \"%s\" (%s)\n",
                          fileName, pathError.message().c_str());
            return false;
        }
        /* Load stat file and init 2pass algo */
        if (m_param->rc.bStatRead)
        {
            {
                m_expectedBitsSum = 0;
                /* read 1st pass stats */
                const auto statsInput = statsIoPath(statsPath).u8string();
                std::unique_ptr<char, decltype(&x265_free)> statsOwner(
                    x265_slurp_file(reinterpret_cast<const char*>(statsInput.c_str())), &x265_free);
                char* statsBuf = statsOwner.get();
                char* statsIn = statsBuf;
                char* p;
                if (!statsBuf)
                    return false;
                if (m_param->rc.cuTree)
                {
                    auto cutreePath = statsPath;
                    cutreePath += ".cutree";
                    m_cutreeStatFileIn = openCutreeStats(cutreePath);
                    if (!m_cutreeStatFileIn)
                    {
                        x265_log_file(m_param, X265_LOG_ERROR, "can't open stats file %s.cutree\n", fileName);
                        return false;
                    }
                    else if (ferror(m_cutreeStatFileIn))
                    {
                        bool closeFailed = ferror(m_cutreeStatFileIn) != 0;
                        if (fclose(m_cutreeStatFileIn))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log_file(m_param, X265_LOG_WARNING, "failed to close cutree input stats file \"%s.cutree\" after open failure\n", fileName);
                        m_cutreeStatFileIn = nullptr;
                        x265_log_file(m_param, X265_LOG_ERROR, "can't open stats file %s.cutree\n", fileName);
                        return false;
                    }
                    if (m_param->rc.dataShareMode == X265_SHARE_MODE_SHAREDMEM)
                        mapCutreeStats();
                }

                /* check whether 1st pass options were compatible with current options */
                if (std::strncmp(statsBuf, "#options:", 9))
                {
                    x265_log(m_param, X265_LOG_ERROR, "options list in stats file not valid\n");
                    return false;
                }
                {
                    int i, m;
                    uint32_t k, l;
                    bool bErr = false;
                    char *opts = statsBuf;
                    statsIn = std::strchr(statsBuf, '\n');
                    if (!statsIn)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "Malformed stats file\n");
                        return false;
                    }
                    *statsIn = '\0';
                    statsIn++;
                    if ((p = strstr(opts, " input-res=")) == 0 || !parseStatsUintPair(p, " input-res=", 'x', k, l))
                    {
                        x265_log(m_param, X265_LOG_ERROR, "Resolution specified in stats file not valid\n");
                        return false;
                    }
                    uint32_t currentSourceWidth = (uint32_t)(m_param->sourceWidth - sps.conformanceWindow.rightOffset);
                    uint32_t currentSourceHeight = (uint32_t)(m_param->sourceHeight - sps.conformanceWindow.bottomOffset);
                    if (k != currentSourceWidth || l != currentSourceHeight)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "input-res mismatch with 1st pass (%u x %u vs %u x %u)\n",
                            currentSourceWidth, currentSourceHeight, k, l);
                        return false;
                    }
                    if (m_param->rc.cuTree)
                    {
                        int firstQG;
                        if (!parseStatsOptionalIntValue(opts, " qg-size=", firstQG) ||
                            firstQG < 8 || firstQG > 64)
                        {
                            x265_log(m_param, X265_LOG_ERROR, "CU-tree qg-size specified in stats file not valid\n");
                            return false;
                        }
                        if ((firstQG == 8) != (m_param->rc.qgSize == 8))
                        {
                            x265_log(m_param, X265_LOG_ERROR, "CU-tree qg-size layout mismatch with 1st pass (%u vs %d)\n",
                                m_param->rc.qgSize, firstQG);
                            return false;
                        }
                    }
                    if ((p = strstr(opts, " fps=")) == 0 || !parseStatsUintPair(p, " fps=", '/', k, l))
                    {
                        x265_log(m_param, X265_LOG_ERROR, "fps specified in stats file not valid\n");
                        return false;
                    }
                    if (((p = strstr(opts, " vbv-maxrate=")) == 0 || !parseStatsIntValue(p, " vbv-maxrate=", m) || m <= 0) && m_param->rc.rateControlMode == X265_RC_CRF)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "Constant rate-factor is incompatible with 2pass without vbv-maxrate in the previous pass\n");
                        return false;
                    }
                    if (k != m_param->fpsNum || l != m_param->fpsDenom)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "fps mismatch with 1st pass (%u/%u vs %u/%u)\n",
                            m_param->fpsNum, m_param->fpsDenom, k, l);
                        return false;
                    }
                    if (m_param->analysisMultiPassRefine)
                    {
                        if (!parseStatsOptionalIntValue(opts, "ref=", i))
                        {
                            x265_log(m_param, X265_LOG_ERROR, "maxNumReferences specified in stats file not valid\n");
                            return false;
                        }
                        if (i < 1 || i > m_param->maxNumReferences)
                        {
                            x265_log(m_param, X265_LOG_ERROR, "maxNumReferences cannot be less than 1st pass (%d vs %d)\n",
                                i, m_param->maxNumReferences);
                            return false;
                        }
                    }
                    if (m_param->analysisMultiPassRefine || m_param->analysisMultiPassDistortion)
                    {
                        if (!parseStatsOptionalUintValue(opts, "ctu=", k))
                        {
                            x265_log(m_param, X265_LOG_ERROR, "maxCUSize specified in stats file not valid\n");
                            return false;
                        }
                        if (k != m_param->maxCUSize)
                        {
                            x265_log(m_param, X265_LOG_ERROR, "maxCUSize mismatch with 1st pass (%u vs %u)\n",
                                k, m_param->maxCUSize);
                            return false;
                        }
                    }
                    CMP_OPT_FIRST_PASS("bitdepth", m_param->internalBitDepth);
                    CMP_OPT_FIRST_PASS("weightp", m_param->bEnableWeightedPred);
                    CMP_OPT_FIRST_PASS("bframes", m_param->bframes);
                    CMP_OPT_FIRST_PASS("b-pyramid", m_param->bBPyramid);
                    CMP_OPT_FIRST_PASS("open-gop", m_param->bOpenGOP);
                    if (strstr(opts, "max-keyint")) {
                        CMP_OPT_FIRST_PASS("max-keyint", m_param->keyframeMax);
                    }
                    else {
                        CMP_OPT_FIRST_PASS(" keyint", m_param->keyframeMax);
                    }
                    CMP_OPT_FIRST_PASS("scenecut", m_param->scenecutThreshold);
                    CMP_OPT_FIRST_PASS("intra-refresh", m_param->bIntraRefresh);
                    CMP_OPT_FIRST_PASS("frame-dup", m_param->bEnableFrameDuplication);
                    if (m_param->bMultiPassOptRPS)
                    {
                        CMP_OPT_FIRST_PASS("multi-pass-opt-rps", m_param->bMultiPassOptRPS);
                        CMP_OPT_FIRST_PASS("repeat-headers", m_param->bRepeatHeaders);
                        CMP_OPT_FIRST_PASS("min-keyint", m_param->keyframeMin);
                    }

                    if (parseStatsOptionalIntValue(opts, "b-adapt=", i) && i >= X265_B_ADAPT_NONE && i <= X265_B_ADAPT_TRELLIS)
                    {
                        m_param->bFrameAdaptive = i;
                    }
                    else if (std::strstr(opts, "b-adapt="))
                    {
                        x265_log(m_param, X265_LOG_ERROR, "b-adapt method specified in stats file not valid\n");
                        return false;
                    }
                    else if (m_param->bframes)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "b-adapt method specified in stats file not valid\n");
                        return false;
                    }

                    if (parseStatsOptionalIntValue(opts, "rc-lookahead=", i) && i >= 0 && i <= X265_LOOKAHEAD_MAX)
                        m_param->lookaheadDepth = i;
                    else if (std::strstr(opts, "rc-lookahead="))
                    {
                        x265_log(m_param, X265_LOG_ERROR, "rc-lookahead specified in stats file not valid\n");
                        return false;
                    }
                }
                /* find number of pics */
                p = statsIn;
                int numEntries;
                for (numEntries = -1; p; numEntries++)
                    p = std::strchr(p + 1, ';');
                if (!numEntries)
                {
                    x265_log(m_param, X265_LOG_ERROR, "empty stats file\n");
                    return false;
                }
                m_numEntries = numEntries;

                if (m_param->totalFrames < m_numEntries && m_param->totalFrames > 0)
                {
                    x265_log(m_param, X265_LOG_WARNING, "2nd pass has fewer frames than 1st pass (%d vs %d)\n",
                        m_param->totalFrames, m_numEntries);
                }
                if (m_param->totalFrames > m_numEntries && !m_param->bEnableFrameDuplication)
                {
                    x265_log(m_param, X265_LOG_ERROR, "2nd pass has more frames than 1st pass (%d vs %d)\n",
                        m_param->totalFrames, m_numEntries);
                    return false;
                }

                m_rce2Pass = new (std::nothrow) RateControlEntry[m_numEntries];
                if (!m_rce2Pass)
                {
                    x265_log(m_param, X265_LOG_ERROR, "Rce Entries for 2 pass cannot be allocated\n");
                    return false;
                }
                m_encOrder = X265_MALLOC(int, m_numEntries);
                if (!m_encOrder)
                {
                    x265_log(m_param, X265_LOG_ERROR, "Encode order for 2 pass cannot be allocated\n");
                    return false;
                }
                /* init all to skipped p frames */
                for (int i = 0; i < m_numEntries; i++)
                {
                    RateControlEntry *rce = &m_rce2Pass[i];
                    m_encOrder[i] = -1;
                    rce->encodeOrder = -1;
                    rce->sliceType = P_SLICE;
                    rce->qScale = rce->newQScale = x265_qp2qScale(20);
                    rce->miscBits = m_ncu + 10;
                    rce->newQp = 0;
                }
                /* read stats */
                p = statsIn;
                for (int i = 0; i < m_numEntries; i++)
                {
                    RateControlEntry *rce, *rcePocOrder;
                    int frameNumber = -1;
                    int encodeOrder = -1;
                    char picType = '\0';
                    int e = -1;
                    int consumedPrefix = 0;
                    char *next;
                    double qpRc, qpAq, qNoVbv, qRceq;
                    next = strstr(p, ";");
                    if (next)
                        *next++ = 0;
                    if (!parseStatsPrefix(p, frameNumber, encodeOrder, consumedPrefix))
                        e = -1;
                    else
                        e = 2;
                    if (frameNumber < 0 || frameNumber >= m_numEntries)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "bad frame number (%d) at stats line %d\n", frameNumber, i);
                        return false;
                    }
                    if (encodeOrder < 0 || encodeOrder >= m_numEntries)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "bad encode order (%d) at stats line %d\n", encodeOrder, i);
                        return false;
                    }
                    rce = &m_rce2Pass[encodeOrder];
                    if (m_encOrder[frameNumber] >= 0)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "duplicate frame number (%d) at stats line %d\n", frameNumber, i);
                        return false;
                    }
                    if (rce->encodeOrder >= 0)
                    {
                        x265_log(m_param, X265_LOG_ERROR, "duplicate encode order (%d) at stats line %d\n", encodeOrder, i);
                        return false;
                    }
                    rce->encodeOrder = encodeOrder;
                    rcePocOrder = &m_rce2Pass[frameNumber];
                    m_encOrder[frameNumber] = encodeOrder;
                    if (!m_param->bMultiPassOptRPS)
                    {
                        int scenecut = 0;
                        e = parseStatsLineFields(p + consumedPrefix, picType, qpRc, qpAq, qNoVbv, qRceq,
                            rce->coeffBits, rce->mvBits, rce->miscBits, rce->iCuCount,
                            rce->pCuCount, rce->skipCuCount, scenecut) ? 14 : -1;
                        rcePocOrder->scenecut = scenecut != 0;
                    }
                    else
                    {
                        char deltaPOC[128] = {};
                        char bUsed[40] = {};
                        e = parseStatsLineFields(p + consumedPrefix, picType, qpRc, qpAq, qNoVbv, qRceq,
                            rce->coeffBits, rce->mvBits, rce->miscBits, rce->iCuCount,
                            rce->pCuCount, rce->skipCuCount, rce->rpsData.numberOfPictures,
                            rce->rpsData.numberOfNegativePictures, rce->rpsData.numberOfPositivePictures,
                            deltaPOC, sizeof(deltaPOC), bUsed, sizeof(bUsed))
                            && splitdeltaPOC(deltaPOC, rce)
                            && splitbUsed(bUsed, rce) ? 18 : -1;
                        rce->rpsIdx = -1;
                    }
                    rce->keptAsRef = true;
                    rce->isIdr = false;
                    if (picType == 'b' || picType == 'p')
                        rce->keptAsRef = false;
                    if (picType == 'I')
                        rce->isIdr = true;
                    if (picType == 'I' || picType == 'i')
                        rce->sliceType = I_SLICE;
                    else if (picType == 'P' || picType == 'p')
                        rce->sliceType = P_SLICE;
                    else if (picType == 'B' || picType == 'b')
                        rce->sliceType = B_SLICE;
                    else
                        e = -1;
                    if ((!m_param->bMultiPassOptRPS && e != 14) || (m_param->bMultiPassOptRPS && e != 18))
                    {
                        x265_log(m_param, X265_LOG_ERROR, "statistics are damaged at line %d, parser out=%d\n", i, e);
                        return false;
                    }
                    rce->qScale = rce->newQScale = x265_qp2qScale(qpRc);
                    rce->qpNoVbv = qNoVbv;
                    rce->qpaRc = qpRc;
                    rce->qpAq = qpAq;
                    rce->qRceq = qRceq;
                    p = next;
                }
                statsOwner.reset();
                if (m_param->rc.rateControlMode != X265_RC_CQP && !initPass2())
                    return false;
            }
        }
        /* Open output file */
        /* If input and output files are the same, output to a temp file
         * and move it to the real name only when it's complete */
        if (m_param->rc.bStatWrite)
        {
            m_statsPath = statsPath;
            m_statsTempDirectory = makeStatsDirectory(statsPath.parent_path(), ".x265-stats-", pathError);
            if (m_statsTempDirectory.empty())
            {
                x265_log_file(m_param, X265_LOG_ERROR, "can't create staging directory for stats file \"%s\" (%s)\n",
                              fileName, pathError.message().c_str());
                return false;
            }
            const auto name = statsPath.filename().u8string();
            m_statsTempPath = statsIoPath(m_statsTempDirectory / (name + u8".temp"));
            const auto statsOutput = m_statsTempPath.u8string();
            const auto* statFileTmpname = reinterpret_cast<const char*>(statsOutput.c_str());
            m_statFileOut = x265_fopen(statFileTmpname, "wbx");
            m_statTempOwned = m_statFileOut != nullptr;
            if (!m_statFileOut)
            {
                x265_log_file(m_param, X265_LOG_ERROR, "can't open stats file %s.temp\n", fileName);
                return false;
            }
            else if (ferror(m_statFileOut))
            {
                bool closeFailed = ferror(m_statFileOut) != 0;
                if (fclose(m_statFileOut))
                    closeFailed = true;
                if (closeFailed)
                    x265_log_file(m_param, X265_LOG_WARNING, "failed to close output stats file \"%s.temp\" after open failure\n", fileName);
                m_statFileOut = nullptr;
                x265_log_file(m_param, X265_LOG_ERROR, "can't open stats file %s.temp\n", fileName);
                return false;
            }
            char* p = x265_param2string(m_param, sps.conformanceWindow.rightOffset, sps.conformanceWindow.bottomOffset);
            const bool headerFailed = !p || fprintf(m_statFileOut, "#options: %s\n", p) < 0;
            X265_FREE(p);
            if (headerFailed)
            {
                x265_log_file(m_param, X265_LOG_ERROR, "can't write stats header to \"%s.temp\"\n", fileName);
                return false;
            }
            if (m_param->rc.cuTree && !m_param->rc.bStatRead)
            {
                m_cutreeTempPath = statsIoPath(m_statsTempDirectory / (name + u8".cutree.temp"));
                const auto cutreeOutput = m_cutreeTempPath.u8string();
                const auto* cutreeFileTmpname = reinterpret_cast<const char*>(cutreeOutput.c_str());
                m_cutreeStatFileOut = x265_fopen(cutreeFileTmpname, "wbx");
                m_cutreeTempOwned = m_cutreeStatFileOut != nullptr;
                if (!m_cutreeStatFileOut)
                {
                    x265_log_file(m_param, X265_LOG_ERROR, "can't open mbtree stats file %s.cutree.temp\n", fileName);
                    return false;
                }
                else if (ferror(m_cutreeStatFileOut))
                {
                    bool closeFailed = ferror(m_cutreeStatFileOut) != 0;
                    if (fclose(m_cutreeStatFileOut))
                        closeFailed = true;
                    if (closeFailed)
                        x265_log_file(m_param, X265_LOG_WARNING, "failed to close cutree output stats file \"%s.cutree.temp\" after open failure\n", fileName);
                    m_cutreeStatFileOut = nullptr;
                    x265_log_file(m_param, X265_LOG_ERROR, "can't open mbtree stats file %s.cutree.temp\n", fileName);
                    return false;
                }
            }
        }
        if (m_param->rc.cuTree && !m_cuTreeStats.qpBuffer[0])
        {
            const int count = m_param->rc.qgSize == 8 ? m_ncu * 4 : m_ncu;
            const int buffers = m_param->bBPyramid && m_param->rc.bStatRead ? 2 : 1;
            for (int i = 0; i < buffers; i++)
            {
                m_cuTreeStats.qpBuffer[i] = X265_MALLOC(uint16_t, count);
                if (!m_cuTreeStats.qpBuffer[i])
                {
                    x265_log(m_param, X265_LOG_ERROR, "unable to allocate CU-tree stats buffer\n");
                    return false;
                }
            }
            m_cuTreeStats.qpBufPos = -1;
        }
    }
    return true;
}

void RateControl::reconfigureRC()
{
    if (m_isVbv)
    {
        m_param->rc.vbvBufferSize = x265_clip3(0, 2000000, m_param->rc.vbvBufferSize);
        m_param->rc.vbvMaxBitrate = x265_clip3(0, 2000000, m_param->rc.vbvMaxBitrate);
        if (m_param->reconfigWindowSize)
            m_param->rc.vbvMaxBitrate = (int)(m_param->rc.vbvMaxBitrate * (double)(m_fps / m_param->reconfigWindowSize));
        if (m_param->rc.vbvMaxBitrate < m_param->rc.bitrate &&
            m_param->rc.rateControlMode == X265_RC_ABR)
        {
            x265_log(m_param, X265_LOG_WARNING, "max bitrate less than average bitrate, assuming CBR\n");
            m_param->rc.bitrate = m_param->rc.vbvMaxBitrate;
        }

        if (m_param->rc.vbvBufferSize < (int)(m_param->rc.vbvMaxBitrate / m_fps))
        {
            m_param->rc.vbvBufferSize = (int)(m_param->rc.vbvMaxBitrate / m_fps);
            x265_log(m_param, X265_LOG_WARNING, "VBV buffer size cannot be smaller than one frame, using %d kbit\n",
                m_param->rc.vbvBufferSize);
        }
        int vbvBufferSize = m_param->rc.vbvBufferSize * 1000;
        int vbvMaxBitrate = m_param->rc.vbvMaxBitrate * 1000;
        m_bufferRate = vbvMaxBitrate / m_fps;
        m_vbvMaxRate = vbvMaxBitrate;
        m_bufferSize = vbvBufferSize;
        m_singleFrameVbv = m_bufferRate * 1.1 > m_bufferSize;
    }
    if (m_param->rc.rateControlMode == X265_RC_CRF)
    {
        #define CRF_INIT_QP (int)m_param->rc.rfConstant
        m_param->rc.bitrate = 0;
        double baseCplx = m_ncu * (m_param->bframes ? 120 : 80);
        double mbtree_offset = m_param->rc.cuTree ? (1.0 - m_param->rc.qCompress) * 13.5 : 0;
        m_rateFactorConstant = std::pow(baseCplx, 1 - m_qCompress) /
            x265_qp2qScale(m_param->rc.rfConstant + mbtree_offset);
        if (m_param->rc.rfConstantMax)
        {
            m_rateFactorMaxIncrement = m_param->rc.rfConstantMax - m_param->rc.rfConstant;
            if (m_rateFactorMaxIncrement <= 0)
            {
                x265_log(m_param, X265_LOG_WARNING, "CRF max must be greater than CRF\n");
                m_rateFactorMaxIncrement = 0;
            }
        }
        if (m_param->rc.rfConstantMin)
            m_rateFactorMaxDecrement = m_param->rc.rfConstant - m_param->rc.rfConstantMin;
    }
    if (m_param->rc.rateControlMode == X265_RC_CQP)
    {
        m_qp = m_param->rc.qp;
        if (m_qp && !m_param->bLossless)
        {
            m_qpConstant[P_SLICE] = m_qp;
            m_qpConstant[I_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_qp - m_ipOffset + 0.5));
            m_qpConstant[B_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_qp + m_pbOffset + 0.5));
        }
        else
        {
            m_qpConstant[P_SLICE] = m_qpConstant[I_SLICE] = m_qpConstant[B_SLICE] = m_qp;
        }
    }
    m_bitrate = (double)m_param->rc.bitrate * 1000;
}

void RateControl::initHRD(SPS& sps)
{
    int vbvBufferSize = m_param->rc.vbvBufferSize * 1000;
    int vbvMaxBitrate = m_param->rc.vbvMaxBitrate * 1000;

    // Init HRD
    HRDInfo* hrd = &sps.vuiParameters.hrdParameters;
    hrd->cbrFlag = m_isCbr;
    if (m_param->reconfigWindowSize) {
        hrd->cbrFlag = 0;
        vbvMaxBitrate = m_param->decoderVbvMaxRate * 1000;
    }

    // normalize HRD size and rate to the value / scale notation
    hrd->bitRateScale = x265_clip3(0, 15, calcScale(vbvMaxBitrate) - BR_SHIFT);
    hrd->bitRateValue = (vbvMaxBitrate >> (hrd->bitRateScale + BR_SHIFT));

    hrd->cpbSizeScale = x265_clip3(0, 15, calcScale(vbvBufferSize) - CPB_SHIFT);
    hrd->cpbSizeValue = (vbvBufferSize >> (hrd->cpbSizeScale + CPB_SHIFT));
    int bitRateUnscale = hrd->bitRateValue << (hrd->bitRateScale + BR_SHIFT);
    int cpbSizeUnscale = hrd->cpbSizeValue << (hrd->cpbSizeScale + CPB_SHIFT);

    // arbitrary
    #define MAX_DURATION 0.5

    TimingInfo *time = &sps.vuiParameters.timingInfo;
    int maxCpbOutputDelay = (int)(X265_MIN(m_param->keyframeMax * MAX_DURATION * time->timeScale / time->numUnitsInTick, INT_MAX));
    int maxDpbOutputDelay = (int)(sps.maxDecPicBuffering[sps.maxTempSubLayers - 1] * MAX_DURATION * time->timeScale / time->numUnitsInTick);
    int maxDelay = (int)(90000.0 * cpbSizeUnscale / bitRateUnscale + 0.5);

    hrd->initialCpbRemovalDelayLength = 2 + x265_clip3(4, 22, 32 - calcLength(maxDelay));
    hrd->cpbRemovalDelayLength = x265_clip3(4, 31, 32 - calcLength(maxCpbOutputDelay));
    hrd->dpbOutputDelayLength = x265_clip3(4, 31, 32 - calcLength(maxDpbOutputDelay));

    #undef MAX_DURATION
}

bool RateControl::analyseABR2Pass(uint64_t allAvailableBits)
{
    if (m_rce2Pass[0].sliceType == B_SLICE)
    {
        x265_log(m_param, X265_LOG_ERROR, "first frame in encode order cannot be a B frame in 2pass stats\n");
        return false;
    }

    double rateFactor, stepMult;
    double qBlur = m_param->rc.qblur;
    double cplxBlur = m_param->rc.complexityBlur;
    const int filterSize = (int)(qBlur * 4) | 1;
    double expectedBits;
    double *qScale = nullptr, *blurredQscale;
    double baseCplx = m_ncu * (m_param->bframes ? 120 : 80);
    double clippedDuration = CLIP_DURATION(m_frameDuration) / BASE_FRAME_DURATION;
    /* Blur complexities, to reduce local fluctuation of QP.
     * We don't blur the QPs directly, because then one very simple frame
     * could drag down the QP of a nearby complex frame and give it more
     * bits than intended. */
    for (int i = 0; i < m_numEntries; i++)
    {
        double weightSum = 0;
        double cplxSum = 0;
        double weight = 1.0;
        double gaussianWeight;
        /* weighted average of cplx of future frames */
        for (int j = 1; j < cplxBlur * 2 && j < m_numEntries - i; j++)
        {
            int index = i+j;
            RateControlEntry *rcj = &m_rce2Pass[index];
            weight *= 1 - std::pow(rcj->iCuCount / m_ncu, 2);
            if (weight < 0.0001)
                break;
            gaussianWeight = weight * std::exp(-j * j / 200.0);
            weightSum += gaussianWeight;
            cplxSum += gaussianWeight * (qScale2bits(rcj, 1) - rcj->miscBits) / clippedDuration;
        }
        /* weighted average of cplx of past frames */
        weight = 1.0;
        for (int j = 0; j <= cplxBlur * 2 && j <= i; j++)
        {
            int index = i-j;
            RateControlEntry *rcj = &m_rce2Pass[index];
            gaussianWeight = weight * std::exp(-j * j / 200.0);
            weightSum += gaussianWeight;
            cplxSum += gaussianWeight * (qScale2bits(rcj, 1) - rcj->miscBits) / clippedDuration;
            weight *= 1 - std::pow(rcj->iCuCount / m_ncu, 2);
            if (weight < .0001)
                break;
        }
        m_rce2Pass[i].blurredComplexity= cplxSum / weightSum;
    }
    CHECKED_MALLOC(qScale, double, m_numEntries);
    if (filterSize > 1)
    {
        CHECKED_MALLOC(blurredQscale, double, m_numEntries);
    }
    else
        blurredQscale = qScale;

    /* Search for a factor which, when multiplied by the RCEQ values from
     * each frame, adds up to the desired total size.
     * There is no exact closed-form solution because of VBV constraints and
     * because qscale2bits is not invertible, but we can start with the simple
     * approximation of scaling the 1st pass by the ratio of bitrates.
     * The search range is probably overkill, but speed doesn't matter here. */
    expectedBits = 1;
    for (int i = 0; i < m_numEntries; i++)
    {
        RateControlEntry* rce = &m_rce2Pass[i];
        double q = getQScale(rce, 1.0);
        expectedBits += qScale2bits(rce, q);
        m_lastQScaleFor[rce->sliceType] = q;
    }
    stepMult = allAvailableBits / expectedBits;

    rateFactor = 0;
    for (double step = 1E4 * stepMult; step > 1E-7 * stepMult; step *= 0.5)
    {
        expectedBits = 0;
        rateFactor += step;

        m_lastNonBPictType = -1;
        m_lastAccumPNorm = 1;
        m_accumPNorm = 0;

        m_lastQScaleFor[0] = m_lastQScaleFor[1] =
        m_lastQScaleFor[2] = std::pow(baseCplx, 1 - m_qCompress) / rateFactor;

        /* find qscale */
        for (int i = 0; i < m_numEntries; i++)
        {
            RateControlEntry *rce = &m_rce2Pass[i];
            qScale[i] = getQScale(rce, rateFactor);
            m_lastQScaleFor[rce->sliceType] = qScale[i];
        }

        /* fixed I/B qscale relative to P */
        for (int i = 0; i < m_numEntries; i++)
        {
            qScale[i] = getDiffLimitedQScale(&m_rce2Pass[i], qScale[i]);
            X265_CHECK(qScale[i] >= 0, "qScale became negative\n");
        }

        /* smooth curve */
        if (filterSize > 1)
        {
            X265_CHECK(filterSize % 2 == 1, "filterSize not an odd number\n");
            for (int i = 0; i < m_numEntries; i++)
            {
                double q = 0.0, sum = 0.0;
                for (int j = 0; j < filterSize; j++)
                {
                    int idx = i + j - filterSize / 2;
                    double d = idx - i;
                    double coeff = qBlur == 0 ? 1.0 : std::exp(-d * d / (qBlur * qBlur));
                    if (idx < 0 || idx >= m_numEntries)
                        continue;
                    if (m_rce2Pass[i].sliceType != m_rce2Pass[idx].sliceType)
                        continue;
                    q += qScale[idx] * coeff;
                    sum += coeff;
                }
                blurredQscale[i] = q / sum;
            }
        }

        /* find expected bits */
        for (int i = 0; i < m_numEntries; i++)
        {
            RateControlEntry *rce = &m_rce2Pass[i];
            rce->newQScale = clipQscale(nullptr, rce, blurredQscale[i]); // check if needed
            X265_CHECK(rce->newQScale >= 0, "new Qscale is negative\n");
            expectedBits += qScale2bits(rce, rce->newQScale);
        }

        if (expectedBits > allAvailableBits)
            rateFactor -= step;
    }

    X265_FREE(qScale);
    if (filterSize > 1)
        X265_FREE(blurredQscale);
    if (m_isVbv)
    if (!vbv2Pass(allAvailableBits, m_numEntries - 1, 0))
            return false;
    expectedBits = countExpectedBits(0, m_numEntries - 1);
    if (std::fabs(expectedBits / allAvailableBits - 1.0) > 0.01)
    {
        double avgq = 0;
        for (int i = 0; i < m_numEntries; i++)
            avgq += m_rce2Pass[i].newQScale;
        avgq = x265_qScale2qp(avgq / m_numEntries);

        if (expectedBits > allAvailableBits || !m_isVbv)
            x265_log(m_param, X265_LOG_WARNING, "Error: 2pass curve failed to converge\n");
        x265_log(m_param, X265_LOG_WARNING, "target: %.2f kbit/s, expected: %.2f kbit/s, avg QP: %.4f\n",
                 (double)m_param->rc.bitrate,
                 expectedBits * m_fps / (m_numEntries * 1000.),
                 avgq);
        if (expectedBits < allAvailableBits && avgq < m_param->rc.qpMin + 2)
        {
            if (m_param->rc.qpMin > 0)
                x265_log(m_param, X265_LOG_WARNING, "try reducing target bitrate or reducing qp_min (currently %d)\n", m_param->rc.qpMin);
            else
                x265_log(m_param, X265_LOG_WARNING, "try reducing target bitrate\n");
        }
        else if (expectedBits > allAvailableBits && avgq > m_param->rc.qpMax - 2)
        {
            if (m_param->rc.qpMax < QP_MAX_MAX)
                x265_log(m_param, X265_LOG_WARNING, "try increasing target bitrate or increasing qp_max (currently %d)\n", m_param->rc.qpMax);
            else
                x265_log(m_param, X265_LOG_WARNING, "try increasing target bitrate\n");
        }
        else if (!(m_2pass && m_isVbv))
            x265_log(m_param, X265_LOG_WARNING, "internal error\n");
    }

    return true;

fail:
    X265_FREE(qScale);
    x265_log(m_param, X265_LOG_WARNING, "two-pass ABR initialization failed\n");
    return false;
}

bool RateControl::initPass2()
{
    m_start = 0;
    m_isQpModified = true;
    uint64_t allConstBits = 0;
    uint64_t allAvailableBits = uint64_t(m_param->rc.bitrate * 1000. * m_numEntries * m_frameDuration);
    int startIndex, endIndex;
    int fps = X265_MIN(m_param->keyframeMax, (int)(m_fps + 0.5));
    int distance = fps << 1;
    distance = distance > m_param->keyframeMax ? (m_param->keyframeMax << 1) : m_param->keyframeMax;
    startIndex = endIndex = 0;
    double targetBits = 0;
    double expectedBits = 0;
    double targetBits2 = 0;
    double expectedBits2 = 0;
    double cpxSum = 0;
    double cpxSum2 = 0;

    if (m_param->rc.rateControlMode == X265_RC_ABR)
    {
        for (endIndex = m_start; endIndex < m_numEntries; endIndex++)
        {
            allConstBits += m_rce2Pass[endIndex].miscBits;
        }

        if (allAvailableBits < allConstBits)
        {
            x265_log(m_param, X265_LOG_ERROR, "requested bitrate is too low. estimated minimum is %d kbps\n",
                (int)(allConstBits * m_fps / (m_numEntries - m_start) * 1000.));
            return false;
        }
        if (!analyseABR2Pass(allAvailableBits))
            return false;

        return true;
    }

    if (m_isQpModified)
    {
        return true;
    }

    if (m_start + (fps << 1) > m_numEntries)
    {
        return true;
    }

    for (startIndex = m_start, endIndex = m_numEntries - 1; startIndex < endIndex; startIndex++, endIndex--)
    {
        cpxSum += m_rce2Pass[startIndex].qScale / m_rce2Pass[startIndex].coeffBits;
        cpxSum2 += m_rce2Pass[endIndex].qScale / m_rce2Pass[endIndex].coeffBits;

        RateControlEntry *rce = &m_rce2Pass[startIndex];
        targetBits += qScale2bits(rce, x265_qp2qScale(rce->qpNoVbv));
        expectedBits += qScale2bits(rce, rce->qScale);

        rce = &m_rce2Pass[endIndex];
        targetBits2 += qScale2bits(rce, x265_qp2qScale(rce->qpNoVbv));
        expectedBits2 += qScale2bits(rce, rce->qScale);
    }

    if (expectedBits < 0.95 * targetBits || expectedBits2 < 0.95 * targetBits2)
    {
        if (cpxSum / cpxSum2 < 0.95 || cpxSum2 / cpxSum < 0.95)
        {
            m_isQpModified = true;
            m_isGopReEncoded = true;

            m_shortTermCplxSum = 0;
            m_shortTermCplxCount = 0;
            m_framesDone = m_start;

            for (startIndex = m_start; startIndex < m_numEntries; startIndex++)
            {
                m_shortTermCplxSum *= 0.5;
                m_shortTermCplxCount *= 0.5;
                m_shortTermCplxSum += m_rce2Pass[startIndex].currentSatd / (CLIP_DURATION(m_frameDuration) / BASE_FRAME_DURATION);
                m_shortTermCplxCount++;
            }

            m_bufferFill = m_rce2Pass[m_start - 1].bufferFill;
            m_bufferFillFinal = m_rce2Pass[m_start - 1].bufferFillFinal;
            m_bufferFillActual = m_rce2Pass[m_start - 1].bufferFillActual;

            m_reencode = m_start;
            m_start = m_numEntries;
        }
        else
        {

            m_isQpModified = false;
            m_isGopReEncoded = false;
        }
    }
    else
    {

        m_isQpModified = false;
        m_isGopReEncoded = false;
    }

    m_start = X265_MAX(m_start, m_numEntries - distance + m_param->keyframeMax);

    return true;
}

bool RateControl::vbv2Pass(uint64_t allAvailableBits, int endPos, int startPos)
{
    /* for each interval of bufferFull .. underflow, uniformly increase the qp of all
     * frames in the interval until either buffer is full at some intermediate frame or the
     * last frame in the interval no longer underflows.  Recompute intervals and repeat.
     * Then do the converse to put bits back into overflow areas until target size is met */

    double *fills;
    double expectedBits = 0;
    double adjustment;
    double prevBits = 0;
    int t0, t1;
    double qScaleMin = x265_qp2qScale(m_param->rc.qpMin);
    double qScaleMax = x265_qp2qScale(m_param->rc.qpMax);
    int adjMin, adjMax;
    CHECKED_MALLOC(fills, double, m_numEntries + 1);
    fills++;

    /* adjust overall stream size */
    do
    {
        prevBits = expectedBits;

        if (expectedBits)
        {   /* not first iteration */
            adjustment = X265_MAX(X265_MIN(expectedBits / allAvailableBits, 0.999), 0.9);
            fills[-1] = m_bufferSize * m_param->rc.vbvBufferInit;
            t0 = startPos;
            /* fix overflows */
            adjMin = 1;
            while (adjMin && findUnderflow(fills, &t0, &t1, 1, endPos))
            {
                adjMin = fixUnderflow(t0, t1, adjustment, qScaleMin, qScaleMax);
                t0 = t1;
            }
        }

        fills[-1] = m_bufferSize * (1. - m_param->rc.vbvBufferInit);
        t0 = 0;
        /* fix underflows -- should be done after overflow, as we'd better undersize target than underflowing VBV */
        adjMax = 1;
        while (adjMax && findUnderflow(fills, &t0, &t1, 0, endPos))
            adjMax = fixUnderflow(t0, t1, 1.001, qScaleMin, qScaleMax);
        expectedBits = countExpectedBits(startPos, endPos);
    }
    while ((expectedBits < .995 * allAvailableBits) && ((int64_t)(expectedBits+.5) > (int64_t)(prevBits+.5)) && !(m_param->rc.rateControlMode == X265_RC_CRF));
    if (!adjMax)
        x265_log(m_param, X265_LOG_WARNING, "vbv-maxrate issue, qpmax or vbv-maxrate too low\n");
    /* store expected vbv filling values for tracking when encoding */
    for (int i = startPos; i <= endPos; i++)
        m_rce2Pass[i].expectedVbv = m_bufferSize - fills[i];
    X265_FREE(fills - 1);
    return true;

fail:
    x265_log(m_param, X265_LOG_ERROR, "malloc failure in two-pass VBV init\n");
    return false;
}

/* In 2pass, force the same frame types as in the 1st pass */
int RateControl::rateControlSliceType(int frameNum)
{
    if (m_baseParam->rc.bStatRead)
    {
        if (frameNum >= m_numEntries)
        {
            /* We could try to initialize everything required for ABR and
             * adaptive B-frames, but that would be complicated.
             * So just calculate the average QP used so far. */
            m_param->rc.qp = (m_accumPQp < 1) ? ABR_INIT_QP_MAX : (int)(m_accumPQp + 0.5);
            m_qpConstant[P_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, m_param->rc.qp);
            m_qpConstant[I_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_param->rc.qp - m_ipOffset + 0.5));
            m_qpConstant[B_SLICE] = x265_clip3(QP_MIN, QP_MAX_MAX, (int)(m_param->rc.qp + m_pbOffset + 0.5));

            x265_log(m_param, X265_LOG_ERROR, "2nd pass has more frames than 1st pass (%d)\n", m_numEntries);
            x265_log(m_param, X265_LOG_ERROR, "continuing anyway, at constant QP=%d\n", m_param->rc.qp);
            if (m_param->bFrameAdaptive)
                x265_log(m_param, X265_LOG_ERROR, "disabling adaptive B-frames\n");

            m_isAbr = 0;
            m_2pass = 0;
            m_param->rc.rateControlMode = X265_RC_CQP;
            m_param->rc.bStatRead = 0;
            m_param->bFrameAdaptive = 0;
            m_param->scenecutThreshold = 0;
            m_param->bHistBasedSceneCut = 0;
            m_param->rc.cuTree = 0;
            if (m_param->bframes > 1)
                m_param->bframes = 1;
            return X265_TYPE_AUTO;
        }
        int index = m_encOrder[frameNum];
        int frameType = m_rce2Pass[index].sliceType == I_SLICE ? (m_rce2Pass[index].isIdr ? X265_TYPE_IDR : X265_TYPE_I)
                        : m_rce2Pass[index].sliceType == P_SLICE ? X265_TYPE_P
                        : (m_rce2Pass[index].sliceType == B_SLICE && m_rce2Pass[index].keptAsRef ? X265_TYPE_BREF : X265_TYPE_B);
        return frameType;
    }
    else
        return X265_TYPE_AUTO;
}

void RateControl::initFramePredictors()
{
    /* Frame Predictors used in vbv */
    for (int i = 0; i < 4; i++)
    {
        m_pred[i].coeffMin = 1.0 / 4;
        m_pred[i].coeff = 1.0;
        m_pred[i].count = 1.0;
        m_pred[i].decay = 0.5;
        m_pred[i].offset = 0.0;
    }
    m_pred[0].coeff = m_pred[3].coeff = 0.75;
    m_pred[0].coeffMin = m_pred[3].coeffMin = 0.75 / 4;
    if (m_isGrainEnabled) // when tuned for grain 
    {
        m_pred[1].coeffMin = 0.75 / 4;
        m_pred[1].coeff = 0.75;
        m_pred[0].coeff = m_pred[3].coeff = 0.75;
        m_pred[0].coeffMin = m_pred[3].coeffMin = 0.75 / 4;
    }
}

int RateControl::rateControlStart(Frame* curFrame, RateControlEntry* rce, Encoder* enc)
{
    int orderValue = m_startEndOrder.get();
    int startOrdinal = rce->encodeOrder * 2;

    while (orderValue < startOrdinal && !m_bTerminated.load())
        orderValue = m_startEndOrder.waitForChange(orderValue);

    if (!curFrame)
    {
        // faked rateControlStart calls when the encoder is flushing
        m_startEndOrder.incr();
        return 0;
    }

    FrameData& curEncData = *curFrame->m_encData;
    m_curSlice = curEncData.m_slice;
    m_sliceType = m_curSlice->m_sliceType;
#if ENABLE_SCC_EXT
    if(m_param->bEnableSCC)
        m_sliceType = m_curSlice->m_origSliceType;
#endif
    rce->sliceType = m_sliceType;
    rce->poc = m_curSlice->m_poc;
    if (!m_2pass)
        rce->keptAsRef = IS_REFERENCED(curFrame);
    m_predType = getPredictorType(curFrame->m_lowres.sliceType, m_sliceType);

    if (!m_param->bResetZoneConfig && (rce->encodeOrder % m_param->reconfigWindowSize == 0))
    {
        int index = m_zoneBufferIdx % m_param->rc.zonefileCount;
        int read = m_top->zoneReadCount[index].get();
        int write = m_top->zoneWriteCount[index].get();
        if (write <= read)
            write = m_top->zoneWriteCount[index].waitForChange(write);
        m_zoneBufferIdx++;

        for (int i = 0; i < m_param->rc.zonefileCount; i++)
        {
            if (m_param->rc.zones[i].startFrame == rce->encodeOrder)
            {
                m_param->rc.bitrate = m_param->rc.zones[i].zoneParam->rc.bitrate;
                m_param->rc.vbvMaxBitrate = m_param->rc.zones[i].zoneParam->rc.vbvMaxBitrate;
                memcpy(m_relativeComplexity, m_param->rc.zones[i].relativeComplexity, sizeof(double) * m_param->reconfigWindowSize);
                reconfigureRC();
                m_isCbr = 1; /* Always vbvmaxrate == bitrate here*/
                m_top->zoneReadCount[i].incr();
            }
        }
    }
    
    
    if (m_staticZonefile)
    {
        const x265_param* zoneSchedule = enc->m_zoneParam;
        for (int i = 0; i < zoneSchedule->rc.zonefileCount; i++)
        {
            const x265_zone& zone = zoneSchedule->rc.zones[i];
            if (zone.startFrame == rce->encodeOrder)
            {
                const double previousBitrate = m_bitrate;
                m_param = zone.zoneParam;
                reconfigureRC();
                const bool resetHistory = !m_param->bNoResetZoneConfig;
                if (resetHistory)
                {
                    reset();
                    if (!m_2pass)
                    {
                        m_zoneResetOrder = rce->encodeOrder;
                        m_lastPredictorReset = rce->encodeOrder;
                        m_residualFrames = m_partialResidualFrames = 0;
                        m_isAbrReset = false;
                        m_lastAbrResetPoc = -1;
                    }
                }
                if (m_2pass && m_rce2Pass && !m_param->rc.bStatWrite && m_param->rc.rateControlMode == X265_RC_ABR &&
                    (resetHistory || m_bitrate != previousBitrate))
                {
                    const int index = m_encOrder[rce->poc];
                    const int64_t oldExpected = (int64_t)m_rce2Pass[index].expectedBits;
                    // Keep the new expected-bit curve continuous at this frame.
                    if (!initPass2())
                        enc->m_aborted = true;
                    else
                        m_expectedBitsOffset += oldExpected - (int64_t)m_rce2Pass[index].expectedBits;
                }
                break;
            }
        }
    }

    rce->sbrcSegmentStart = -1;
    if (m_param->bEnableSBRC)
        startSbrcSegment(*curFrame, *rce);

    if (m_param->rc.bStatRead)
    {
        X265_CHECK(rce->poc >= 0 && rce->poc < m_numEntries, "bad encode ordinal\n");
        int index = m_encOrder[rce->poc];
        copyRceData(rce, &m_rce2Pass[index]);
    }
    rce->isActive.store(true);
    if (!m_param->rc.bStatRead)
        rce->scenecut = false;
    rce->usesAq = m_param->rc.aqMode || m_param->bAQMotion ||
                  (m_param->analysisMultiPassDistortion && m_param->rc.bStatRead);
    rce->targetBitrate = m_bRcReConfig ? curFrame->m_targetBitrate * 1000 : m_bitrate;
    rce->reportedCrf = m_bRcReConfig ? curFrame->m_targetCrf :
        m_param->rc.rfConstant + (m_sliceType == I_SLICE ? -m_ipOffset : m_sliceType == B_SLICE ? m_pbOffset : 0);
    rce->isFadeEnd = curFrame->m_lowres.bIsFadeEnd;
    bool isRefFrameScenecut = m_sliceType!= I_SLICE && m_curSlice->m_refFrameList[0][0]->m_lowres.bScenecut;
    m_isFirstMiniGop = m_sliceType == I_SLICE ? true : m_isFirstMiniGop;
    if (curFrame->m_lowres.bScenecut)
    {
        m_isSceneTransition = true;
        rce->scenecut = true;
        m_lastPredictorReset = rce->encodeOrder;

        initFramePredictors();
    }
    else if (m_sliceType != B_SLICE && !isRefFrameScenecut)
        m_isSceneTransition = false;

    if (rce->encodeOrder < m_lastPredictorReset + m_param->frameNumThreads)
    {
        rce->rowPreds[0][0].count = 0;
    }

    rce->bLastMiniGopBFrame = curFrame->m_lowres.bLastMiniGopBFrame;
    rce->bufferRate = m_bufferRate;
    rce->rowCplxrSum = 0.0;
    rce->rowTotalBits = 0;
    if (m_isVbv)
    {
        rce->rowVbv = { m_param->totalFrames, (double)m_param->rc.qpMin, (double)m_param->rc.qpMax,
                        (double)m_param->rc.qpStep, m_rateFactorMaxIncrement, m_rateFactorMaxDecrement,
                        m_bufferSize, m_bitrate, !!m_param->rc.bEnableConstVbv, !!m_param->rc.bStrictCbr,
                        m_isCbr, m_singleFrameVbv, m_param->rc.rfConstantMin != 0 };
        if (rce->rowPreds[0][0].count == 0)
        {
            for (int i = 0; i < 3; i++)
            {
                for (int j = 0; j < 2; j++)
                {
                    rce->rowPreds[i][j].coeffMin = 0.25 / 4;
                    rce->rowPreds[i][j].coeff = 0.25;
                    rce->rowPreds[i][j].count = 1.0;
                    rce->rowPreds[i][j].decay = 0.5;
                    rce->rowPreds[i][j].offset = 0.0;
                }
            }
        }
        rce->rowPred[0] = &rce->rowPreds[m_sliceType][0];
        rce->rowPred[1] = &rce->rowPreds[m_sliceType][1];
        m_predictedBits = m_totalBits;
        updateVbvPlan(enc);
        rce->bufferFill = m_bufferFill;
        rce->vbvEndAdj = false;
         if (m_param->vbvBufferEnd && ((curFrame->vbvEndFlag) || ((m_param->totalFrames) && (rce->encodeOrder >= (m_param->vbvEndFrameAdjust * m_param->totalFrames)))))
         {
              if (m_totalFrames == -1)
                   m_totalFrames = curFrame->vbvEndFlag ? static_cast<int>((1 / m_param->vbvEndFrameAdjust) * rce->encodeOrder) : m_param->totalFrames;
              rce->remainingVbvEndFrames = ((m_totalFrames) - (rce->encodeOrder));
              rce->vbvEndAdj = true;
              rce->targetFill = 0;
         }

        int mincr = enc->m_vps.ptl.minCrForLevel;
        /* Profiles above Main10 don't require maxAU size check, so just set the maximum to a large value. */
        if (enc->m_vps.ptl.profileIdc[0] > Profile::MAIN10 || enc->m_vps.ptl.levelIdc == Level::NONE)
            rce->frameSizeMaximum = 1e9;
        else
        {
            /* The spec has a special case for the first frame. */
            if (curFrame->m_lowres.bKeyframe)
            {
                /* 1.5 * (Max( PicSizeInSamplesY, fR * MaxLumaSr) + MaxLumaSr * (AuCpbRemovalTime[ 0 ] -AuNominalRemovalTime[ 0 ])) ? MinCr */
                double fr = 1. / 300;
                int picSizeInSamplesY = m_param->sourceWidth * m_param->sourceHeight;
                rce->frameSizeMaximum = 8 * 1.5 * X265_MAX(picSizeInSamplesY, fr * enc->m_vps.ptl.maxLumaSrForLevel) / mincr;
            }
            else
            {
                /* 1.5 * MaxLumaSr * (AuCpbRemovalTime[ n ] - AuCpbRemovalTime[ n - 1 ]) / MinCr */
                rce->frameSizeMaximum = 8 * 1.5 * enc->m_vps.ptl.maxLumaSrForLevel * m_frameDuration / mincr;
            }
            rce->frameSizeMaximum *= m_param->maxAUSizeFactor;
        }
    }

    ///< regenerate the qp
    if (!m_isAbr && m_2pass && m_param->rc.rateControlMode == X265_RC_CRF)
    {
        if (!m_param->rc.bEncFocusedFramesOnly)
        {
            rce->qpPrev = x265_qScale2qp(rce->qScale);
            if (m_param->bEnableSceneCutAwareQp)
            {
                double lqmin = m_lmin[m_sliceType];
                double lqmax = m_lmax[m_sliceType];
                if (m_param->bEnableSceneCutAwareQp & FORWARD)
                    rce->newQScale = forwardMasking(curFrame, rce->newQScale);
                if (m_param->bEnableSceneCutAwareQp & BACKWARD)
                    rce->newQScale = backwardMasking(curFrame, rce->newQScale);
                rce->newQScale = x265_clip3(lqmin, lqmax, rce->newQScale);
            }
            rce->qScale = rce->newQScale;
            rce->qpaRc = curEncData.m_avgQpRc = curEncData.m_avgQpAq = x265_qScale2qp(rce->newQScale);
            m_qp = int(rce->qpaRc + 0.5);
            rce->frameSizePlanned = qScale2bits(rce, rce->qScale);
            m_framesDone++;
            return m_qp;
        }
        else
        { 
            int index = m_encOrder[rce->poc];
            index++;
            double totalDuration = m_frameDuration;
            for (int j = 0; totalDuration < 1.0 && index < m_numEntries; j++)
            {
                switch (m_rce2Pass[index].sliceType)
                {
                case B_SLICE:
                    curFrame->m_lowres.plannedType[j] = m_rce2Pass[index].keptAsRef ? X265_TYPE_BREF : X265_TYPE_B;
                    break;
                case P_SLICE:
                    curFrame->m_lowres.plannedType[j] = X265_TYPE_P;
                    break;
                case I_SLICE:
                    curFrame->m_lowres.plannedType[j] = m_param->bOpenGOP ? X265_TYPE_I : X265_TYPE_IDR;
                    break;
                default:
                    break;
                }

                curFrame->m_lowres.plannedSatd[j] = m_rce2Pass[index].currentSatd;
                totalDuration += m_frameDuration;
                index++;
            }
        }
    }

    if (m_isAbr || m_2pass) // ABR,CRF
    {
        if (m_isAbr || m_isVbv)
        {
            m_currentSatd = curFrame->m_lowres.satdCost >> (X265_DEPTH - 8);
            /* Update rce for use in rate control VBV later */
            rce->lastSatd = m_currentSatd;
            X265_CHECK(rce->lastSatd, "satdcost cannot be zero\n");
            /* Detect a pattern for B frames with same SATDcost to identify a series of static frames
             * and the P frame at the end of the series marks a possible case for ABR reset logic */
            if (m_param->bframes)
            {
                if (m_sliceType != B_SLICE && m_numBframesInPattern > m_param->bframes)
                {
                    m_isPatternPresent = true;
                }
                else if (m_sliceType == B_SLICE && !IS_REFERENCED(curFrame))
                {
                    if (m_currentSatd != m_lastBsliceSatdCost && !rce->bLastMiniGopBFrame)
                    {
                        m_isPatternPresent = false;
                        m_lastBsliceSatdCost = m_currentSatd;
                        m_numBframesInPattern = 0;
                    }
                    else if (m_currentSatd == m_lastBsliceSatdCost)
                        m_numBframesInPattern++;
                }
            }
            if (rce->isFadeEnd)
                m_isPatternPresent = true;
        }
        /* For a scenecut that occurs within the mini-gop, enable scene transition
         * switch until the next mini-gop to ensure a min qp for all the frames within 
         * the scene-transition mini-gop */

        double q = x265_qScale2qp(rateEstimateQscale(curFrame, rce));
        q = x265_clip3((double)m_param->rc.qpMin, (double)m_param->rc.qpMax, q);
        m_qp = int(q + 0.5);
        q = m_isGrainEnabled ? m_qp : q;
        rce->qpaRc = curEncData.m_avgQpRc = curEncData.m_avgQpAq = q;
        /* copy value of lastRceq into thread local rce struct *to be used in RateControlEnd() */
        rce->qRceq = m_lastRceq;
        accumPQpUpdate();
        curFrame->m_rcData->cumulativePQp = m_accumPQp;
        curFrame->m_rcData->cumulativePNorm = m_accumPNorm;
        for (int i = 0; i < 3; i++)
            curFrame->m_rcData->lastQScaleFor[i] = m_lastQScaleFor[i];
        curFrame->m_rcData->shortTermCplxSum = m_shortTermCplxSum;
        curFrame->m_rcData->shortTermCplxCount = m_shortTermCplxCount;
        if (m_staticZonefile && m_isAbr && !m_param->bNoResetZoneConfig)
            snapshotAbrState(*curFrame->m_rcData);
    }
    else // CQP
    {
        if (m_sliceType == B_SLICE && IS_REFERENCED(curFrame))
            m_qp = (m_qpConstant[B_SLICE] + m_qpConstant[P_SLICE]) / 2;
        else
            m_qp = m_qpConstant[m_sliceType];
        curEncData.m_avgQpAq = curEncData.m_avgQpRc = m_qp;
        
        x265_zone* zone = getZone();
        if (zone)
        {
            if (zone->bForceQp)
                m_qp += zone->qp - m_qpConstant[P_SLICE];
            else
                m_qp -= (int)(6.0 * X265_LOG2(zone->bitrateFactor));
        }
        if (m_bRcReConfig)
        {
            m_qp = curFrame->m_targetQp;
            curEncData.m_avgQpAq = curEncData.m_avgQpRc = m_qp;
        }
    }
    if (m_sliceType != B_SLICE)
    {
        m_lastNonBPictType = m_sliceType;
        m_leadingNoBSatd = m_currentSatd;
    }
    rce->leadingNoBSatd = m_leadingNoBSatd;
    if (curFrame->m_forceqp)
    {
        m_qp = (int32_t)(curFrame->m_forceqp + 0.5) - 1;
        m_qp = x265_clip3(m_param->rc.qpMin, m_param->rc.qpMax, m_qp);
        rce->qpaRc = curEncData.m_avgQpRc = curEncData.m_avgQpAq = m_qp;
        if (m_isAbr || m_2pass)
        {
            rce->qpNoVbv = rce->qpaRc;
            m_lastQScaleFor[m_sliceType] = x265_qp2qScale(rce->qpaRc);
            if (rce->poc == 0)
                 m_lastQScaleFor[P_SLICE] = m_lastQScaleFor[m_sliceType] * std::fabs(m_param->rc.ipFactor);
            rce->frameSizePlanned = predictSize(&m_pred[m_predType], m_qp, (double)m_currentSatd);
        }
    }
    m_framesDone++;

    return m_qp;
}

void RateControl::accumPQpUpdate()
{
    m_accumPQp   *= .95;
    m_accumPNorm *= .95;
    m_accumPNorm += 1;
    if (m_sliceType == I_SLICE)
        m_accumPQp += m_qp + m_ipOffset;
    else
        m_accumPQp += m_qp;
}

int RateControl::getPredictorType(int lowresSliceType, int sliceType)
{
    /* Use a different predictor for B Ref and B frames for vbv frame size predictions */
    if (lowresSliceType == X265_TYPE_BREF)
        return 3;
    return sliceType;
}

double RateControl::getDiffLimitedQScale(RateControlEntry *rce, double q)
{
    // force I/B quants as a function of P quants
    const double lastPqScale = m_lastQScaleFor[P_SLICE];
    if (rce->sliceType == I_SLICE)
    {
        double iq = q;
        double pq = x265_qp2qScale(m_accumPQp / m_accumPNorm);
        double ipFactor = std::fabs(m_param->rc.ipFactor);
        /* don't apply ipFactor if the following frame is also I */
        if (m_accumPNorm <= 0)
            q = iq;
        else if (m_param->rc.ipFactor < 0)
            q = iq / ipFactor;
        else if (m_accumPNorm >= 1)
            q = pq / ipFactor;
        else
            q = m_accumPNorm * pq / ipFactor + (1 - m_accumPNorm) * iq;
    }
    else if (rce->sliceType == B_SLICE)
    {
        if (m_param->rc.pbFactor > 0)
            q = m_lastQScaleFor[m_lastNonBPictType];
        if (!rce->keptAsRef)
            q *= std::fabs(m_param->rc.pbFactor);
    }
    else if (rce->sliceType == P_SLICE
             && m_lastNonBPictType == P_SLICE
             && rce->coeffBits == 0)
    {
        q = lastPqScale;
    }

    /* last qscale / qdiff stuff */
    if (m_lastNonBPictType == rce->sliceType &&
        (rce->sliceType != I_SLICE || m_lastAccumPNorm < 1))
    {
        double maxQscale = m_lastQScaleFor[rce->sliceType] * m_lstep;
        double minQscale = m_lastQScaleFor[rce->sliceType] / m_lstep;
        q = x265_clip3(minQscale, maxQscale, q);
    }

    m_lastQScaleFor[rce->sliceType] = q;
    if (rce->sliceType != B_SLICE)
        m_lastNonBPictType = rce->sliceType;
    if (rce->sliceType == I_SLICE)
    {
        m_lastAccumPNorm = m_accumPNorm;
        m_accumPNorm = 0;
        m_accumPQp = 0;
    }
    if (rce->sliceType == P_SLICE)
    {
        double mask = 1 - std::pow(rce->iCuCount / m_ncu, 2);
        m_accumPQp   = mask * (x265_qScale2qp(q) + m_accumPQp);
        m_accumPNorm = mask * (1 + m_accumPNorm);
    }

    return q;
}

double RateControl::countExpectedBits(int startPos, int endPos)
{
    double expectedBits = 0;
    for (int i = startPos; i <= endPos; i++)
    {
        RateControlEntry *rce = &m_rce2Pass[i];
        rce->expectedBits = (uint64_t)expectedBits;
        expectedBits += qScale2bits(rce, rce->newQScale);
    }
    return expectedBits;
}

bool RateControl::findUnderflow(double *fills, int *t0, int *t1, int over, int endPos)
{
    /* find an interval ending on an overflow or underflow (depending on whether
     * we're adding or removing bits), and starting on the earliest frame that
     * can influence the buffer fill of that end frame. */
    const double bufferMin = .1 * m_bufferSize;
    const double bufferMax = .9 * m_bufferSize;
    double fill = fills[*t0 - 1];
    double parity = over ? 1. : -1.;
    int start = -1, end = -1;
    for (int i = *t0; i <= endPos; i++)
    {
        fill += (m_frameDuration * m_vbvMaxRate -
                 qScale2bits(&m_rce2Pass[i], m_rce2Pass[i].newQScale)) * parity;
        fill = x265_clip3(0.0, m_bufferSize, fill);
        fills[i] = fill;
        if (fill <= bufferMin || i == 0)
        {
            if (end >= 0)
                break;
            start = i;
        }
        else if (fill >= bufferMax && start >= 0)
            end = i;
    }
    *t0 = start;
    *t1 = end;
    return start >= 0 && end >= 0;
}

bool RateControl::fixUnderflow(int t0, int t1, double adjustment, double qscaleMin, double qscaleMax)
{
    double qscaleOrig, qscaleNew;
    bool adjusted = false;
    if (t0 > 0)
        t0++;
    for (int i = t0; i <= t1; i++)
    {
        qscaleOrig = m_rce2Pass[i].newQScale;
        qscaleOrig = x265_clip3(qscaleMin, qscaleMax, qscaleOrig);
        qscaleNew  = qscaleOrig * adjustment;
        qscaleNew  = x265_clip3(qscaleMin, qscaleMax, qscaleNew);
        m_rce2Pass[i].newQScale = qscaleNew;
        adjusted = adjusted || (qscaleNew != qscaleOrig);
    }
    return adjusted;
}

bool RateControl::cuTreeReadFor2Pass(Frame* frame)
{
    const x265_param* statsParam = m_staticZonefile ? m_top->m_zoneParam : m_param;
    auto failCutreeRead = [this, statsParam]()
    {
        unmapCutreeStats();
        if (m_cutreeStatFileIn)
        {
            const char* fileName = statsParam->rc.statFileName;
            if (!std::strlen(fileName))
                fileName = s_defaultStatFileName;

            char* cutreeFileName = x265_strcatFilename(fileName, ".cutree");
            bool closeFailed = ferror(m_cutreeStatFileIn) != 0;
            if (fclose(m_cutreeStatFileIn))
                closeFailed = true;
            if (closeFailed)
                x265_log_file(statsParam, X265_LOG_WARNING, "failed to close cutree input stats file \"%s\" after read failure\n", cutreeFileName ? cutreeFileName : fileName);
            X265_FREE(cutreeFileName);
            m_cutreeStatFileIn = nullptr;
        }
    };

    if (frame->m_poc >= m_numEntries)
        return true;
    int index = m_encOrder[frame->m_poc];
    uint8_t sliceTypeActual = (uint8_t)m_rce2Pass[index].sliceType;
    int ncu;
    if (statsParam->rc.qgSize == 8)
        ncu = m_ncu * 4;
    else
        ncu = m_ncu;
    if (m_rce2Pass[index].keptAsRef)
    {
        /* TODO: We don't need pre-lookahead to measure AQ offsets, but there is currently
         * no way to signal this */
        uint8_t type;
        if (m_cuTreeStats.qpBufPos < 0)
        {
            do
            {
                m_cuTreeStats.qpBufPos++;

                if (!m_cutreeStatFileIn)
                    goto readError;
                if (m_cutreeMapped)
                {
                    const size_t qpBytes = size_t(ncu) * sizeof(uint16_t);
                    if (m_cutreeMappedSize - m_cutreeMappedOffset < sizeof(type) + qpBytes)
                        goto fail;
                    const uint8_t* record = m_cutreeMapped + m_cutreeMappedOffset;
                    type = *record;
                    std::memcpy(m_cuTreeStats.qpBuffer[m_cuTreeStats.qpBufPos], record + sizeof(type), qpBytes);
                    m_cutreeMappedOffset += sizeof(type) + qpBytes;
                }
                else
                {
                    if (!fread(&type, 1, 1, m_cutreeStatFileIn))
                        goto fail;
                    if (fread(m_cuTreeStats.qpBuffer[m_cuTreeStats.qpBufPos], sizeof(uint16_t), ncu, m_cutreeStatFileIn) != (size_t)ncu)
                        goto fail;
                }

                if (type != sliceTypeActual && (m_cuTreeStats.qpBufPos == 1 || !m_cuTreeStats.qpBuffer[1]))
                {
                    x265_log(statsParam, X265_LOG_ERROR, "CU-tree frametype %d doesn't match actual frametype %d.\n", type, sliceTypeActual);
                    failCutreeRead();
                    return false;
                }
            }
            while(type != sliceTypeActual);
        }
        primitives.fix8Unpack(frame->m_lowres.qpCuTreeOffset, m_cuTreeStats.qpBuffer[m_cuTreeStats.qpBufPos], ncu);
        for (int i = 0; i < ncu; i++)
            frame->m_lowres.invQscaleFactor[i] = x265_exp2fix8(frame->m_lowres.qpCuTreeOffset[i]);
        m_cuTreeStats.qpBufPos--;
    }
    return true;

fail:
    if (m_cutreeStatFileIn && ferror(m_cutreeStatFileIn))
        goto readError;
    x265_log(statsParam, X265_LOG_ERROR, "Incomplete CU-tree stats file.\n");
    failCutreeRead();
    return false;

readError:
    x265_log(statsParam, X265_LOG_ERROR, "CU-tree stats file read failure.\n");
    failCutreeRead();
    return false;
}

double RateControl::tuneAbrQScaleFromFeedback(double qScale)
{
    double abrBuffer = 2 * m_rateTolerance * m_bitrate;
    /* use framesDone instead of POC as poc count is not serial with bframes enabled */
    double overflow = 1.0;
    double timeDone = (double)(m_framesDone - m_param->frameNumThreads + 1) * m_frameDuration;
    double wantedBits = timeDone * m_bitrate;
    int64_t encodedBits = m_totalBits;
    if (m_param->totalFrames && m_param->totalFrames <= 2 * m_fps)
    {
        abrBuffer = m_param->totalFrames * (m_bitrate / m_fps);
        encodedBits = m_encodedBits;
    }

    if (wantedBits > 0 && encodedBits > 0 && (!m_partialResidualFrames || 
        m_param->rc.bStrictCbr || m_isGrainEnabled || (m_bRcReConfig && m_param->rc.rateControlMode == X265_RC_ABR)))
    {
        abrBuffer *= X265_MAX(1, std::sqrt(timeDone));
        overflow = x265_clip3(.5, 2.0, 1.0 + (encodedBits - wantedBits) / abrBuffer);
        if (m_bRcReConfig && overflow > 1.05)
            qScale *= m_lstep;
        if (m_bRcReConfig && overflow < 0.95)
            qScale /= m_lstep;
        qScale *= overflow;
    }
    return qScale;
}

double RateControl::tuneQScaleForZone(RateControlEntry *rce, double qScale)
{
    rce->frameSizePlanned = predictSize(&m_pred[m_predType], qScale, (double)m_currentSatd);
    int loop = 0;

    double availableBits = (double)m_param->rc.bitrate * 1000 * m_relativeComplexity[rce->encodeOrder % m_param->reconfigWindowSize];

    // Tune qScale to adhere to the available frame bits.
    for (int i = 0; i < 1000 && loop != 3; i++)
    {
        if (rce->frameSizePlanned < availableBits)
        {
            qScale = qScale / 1.01;
            loop = loop | 1;
        }
        else if (rce->frameSizePlanned > availableBits)
        {
            qScale = qScale * 1.01;
            loop = loop | 2;
        }
        rce->frameSizePlanned = predictSize(&m_pred[m_predType], qScale, (double)m_currentSatd);
    }
    return qScale;
}

double RateControl::tuneQScaleForGrain(double rcOverflow)
{
    double qpstep = rcOverflow > 1.1 ? rcOverflow : m_lstep;
    double qScaleAvg = x265_qp2qScale(m_avgPFrameQp);
    double  q = m_lastQScaleFor[P_SLICE];
    int curQp = int (x265_qScale2qp(m_lastQScaleFor[P_SLICE]) + 0.5);
    double curBitrate = m_qpToEncodedBits[curQp] * int(m_fps + 0.5);
    int newQp = rcOverflow > 1.1 ? curQp + 2 : rcOverflow > 1 ? curQp + 1 : curQp - 1 ;
    double projectedBitrate =  int(m_fps + 0.5) * m_qpToEncodedBits[newQp];
    if (curBitrate > 0 && projectedBitrate > 0)
        q =  abs(projectedBitrate - m_bitrate) < abs (curBitrate - m_bitrate) ? x265_qp2qScale(newQp) : m_lastQScaleFor[P_SLICE];
    else
        q = rcOverflow > 1 ? qScaleAvg * qpstep : rcOverflow < 1 ?  qScaleAvg / qpstep : m_lastQScaleFor[P_SLICE];
    return q;
}

static int resolveQScaleMode(const x265_param& param, int mode)
{
    if (mode >= 1 && mode <= 4)
        return mode;
    return (param.rc.cuTree && !param.rc.hevcAq) ? 1 : 2;
}

double RateControl::rateEstimateQscale(Frame* curFrame, RateControlEntry *rce)
{
    // Queued pictures keep the mode they received at input, even if a later picture is dispatched first.
    const int qScaleMode = resolveQScaleMode(*m_param, curFrame->m_targetQScaleMode);
    double q;

    if (m_2pass)
    {
        if (m_sliceType != rce->sliceType)
        {
            x265_log(m_param, X265_LOG_ERROR, "slice=%c but 2pass stats say %c\n",
                     g_sliceTypeToChar[m_sliceType], g_sliceTypeToChar[rce->sliceType]);
        }
    }

    if (m_bRcReConfig)
    {
        if (m_param->rc.rateControlMode == X265_RC_ABR)
            m_bitrate = (double)curFrame->m_targetBitrate * 1000;
        else if (m_param->rc.rateControlMode == X265_RC_CRF)
        {
            double mbtree_offset = m_param->rc.cuTree ? (1.0 - m_param->rc.qCompress) * 13.5 : 0;
            double qComp = (m_param->rc.cuTree && !m_param->rc.hevcAq) ? 0.99 : m_param->rc.qCompress;
            m_rateFactorConstant = std::pow(m_currentSatd, 1.0 - qComp) /
                x265_qp2qScale(curFrame->m_targetCrf + mbtree_offset);
        }
    }
    if ((m_param->bliveVBV2pass && m_param->rc.rateControlMode == X265_RC_ABR) || m_isAbr)
    {
        int pos = m_sliderPos % s_slidingWindowFrames;
        int addPos = (pos + s_slidingWindowFrames - 1) % s_slidingWindowFrames;
        if (m_sliderPos > s_slidingWindowFrames)
        {
            const static double base = std::pow(0.5, s_slidingWindowFrames - 1);
            m_movingAvgSum -= m_lastRemovedSatdCost * base;
            m_movingAvgSum *= 0.5;
            m_movingAvgSum += m_satdCostWindow[addPos];
        }
        else if (m_sliderPos == s_slidingWindowFrames)
        {
            m_movingAvgSum += m_satdCostWindow[addPos];
        }
        else if (m_sliderPos > 0)
        {
            m_movingAvgSum += m_satdCostWindow[addPos];
            m_movingAvgSum *= 0.5;
        }

        rce->movingAvgSum = m_movingAvgSum;
        m_lastRemovedSatdCost = m_satdCostWindow[pos];
        m_satdCostWindow[pos] = rce->lastSatd;
        m_sliderPos++;
    }

    if((!m_param->bEnableSBRC && m_sliceType == B_SLICE) || (m_param->bEnableSBRC && !IS_REFERENCED(curFrame)))
    {
        /* B-frames don't have independent rate control, but rather get the
         * average QP of the two adjacent P-frames + an offset */
        Slice* prevRefSlice = m_curSlice->m_refFrameList[0][0]->m_encData->m_slice;
        Slice* nextRefSlice = m_curSlice->m_refFrameList[1][0]->m_encData->m_slice;
        double q0 = m_curSlice->m_refFrameList[0][0]->m_encData->m_avgQpRc;
        double q1 = m_curSlice->m_refFrameList[1][0]->m_encData->m_avgQpRc;
        bool i0 = prevRefSlice->m_sliceType == I_SLICE;
        bool i1 = nextRefSlice->m_sliceType == I_SLICE;
        int dt0 = std::abs(m_curSlice->m_poc - prevRefSlice->m_poc);
        int dt1 = std::abs(m_curSlice->m_poc - nextRefSlice->m_poc);

        // Skip taking a reference frame before the Scenecut if ABR has been reset.
        if (m_lastAbrResetPoc >= 0)
        {
            if (prevRefSlice->m_sliceType == P_SLICE && prevRefSlice->m_poc < m_lastAbrResetPoc)
            {
                i0 = i1;
                dt0 = dt1;
                q0 = q1;
            }
        }

        if (prevRefSlice->m_sliceType == B_SLICE && IS_REFERENCED(m_curSlice->m_refFrameList[0][0]))
            q0 -= m_pbOffset / 2;
        if (nextRefSlice->m_sliceType == B_SLICE && IS_REFERENCED(m_curSlice->m_refFrameList[1][0]))
            q1 -= m_pbOffset / 2;
        if (i0 && i1)
            q = (q0 + q1) / 2 + m_ipOffset;
        else if (i0)
            q = q1;
        else if (i1)
            q = q0;
        else if(m_isGrainEnabled && !m_2pass)
                q = q1;
            else
            q = (q0 * dt1 + q1 * dt0) / (dt0 + dt1);

        if (IS_REFERENCED(curFrame))
            q += m_pbOffset / 2;
        else
            q += m_pbOffset;

                /* Set a min qp at scenechanges and transitions */
        if (m_isSceneTransition)
        {
            q = X265_MAX(ABR_SCENECUT_INIT_QP_MIN, q);
            double minScenecutQscale =x265_qp2qScale(ABR_SCENECUT_INIT_QP_MIN); 
            m_lastQScaleFor[P_SLICE] = X265_MAX(minScenecutQscale, m_lastQScaleFor[P_SLICE]);
        }

        if (m_bRcReConfig && m_param->rc.rateControlMode == X265_RC_CRF)
        {
            if (!m_2pass && qScaleMode != 1)
            {
                // This branch skips the short-term complexity update, and the entry may hold another frame's costs.
                rce->coeffBits = (int)m_currentSatd;
                rce->mvBits = 0;
                rce->blurredComplexity = m_currentSatd / (CLIP_DURATION(m_frameDuration) / BASE_FRAME_DURATION);
            }
            double qScale = getQScale(rce, m_rateFactorConstant, qScaleMode);
            q = x265_qScale2qp(qScale);
        }
        double qScale = x265_qp2qScale(q);
        rce->qpNoVbv = q;

        if (m_param->bEnableSBRC)
        {
            qScale = tuneQscaleForSBRC(curFrame, qScale);
            rce->qpNoVbv = x265_qScale2qp(qScale);
        }

        double lmin = 0, lmax = 0;
        if (m_isGrainEnabled && m_isFirstMiniGop)
        {
            lmin = m_lastQScaleFor[P_SLICE] / m_lstep;
            lmax = m_lastQScaleFor[P_SLICE] * m_lstep;
            double tunedQscale = tuneAbrQScaleFromFeedback(qScale);
            double overflow = tunedQscale / qScale;
            if (!m_isAbrReset)
                qScale = x265_clip3(lmin, lmax, qScale);
            m_avgPFrameQp = m_avgPFrameQp == 0 ? rce->qpNoVbv : m_avgPFrameQp;
            if (overflow != 1)
            {
                qScale = tuneQScaleForGrain(overflow);
                q = x265_qScale2qp(qScale);
            }
            rce->qpNoVbv = q;
        }
        /* Scenecut Aware QP offsets*/
        if (m_param->bEnableSceneCutAwareQp)
        {
            double lqmin = m_lmin[m_sliceType];
            double lqmax = m_lmax[m_sliceType];
            if (m_param->bEnableSceneCutAwareQp & FORWARD)
                qScale = forwardMasking(curFrame, qScale);
            if (m_param->bEnableSceneCutAwareQp & BACKWARD)
                qScale = backwardMasking(curFrame, qScale);
            qScale = x265_clip3(lqmin, lqmax, qScale);
            q = x265_qScale2qp(qScale);
            rce->qpNoVbv = q;
        }

        if (m_isVbv)
        {
            lmin = m_lastQScaleFor[P_SLICE] / m_lstep;
            lmax = m_lastQScaleFor[P_SLICE] * m_lstep;

            if (m_isCbr && !m_isGrainEnabled)
            {
                qScale = tuneAbrQScaleFromFeedback(qScale);
                if (!m_isAbrReset)
                    qScale = x265_clip3(lmin, lmax, qScale);
                q = x265_qScale2qp(qScale);
            }

            if (!m_param->bResetZoneConfig)
            {
                double lqmin = m_lmin[m_sliceType];
                double lqmax = m_lmax[m_sliceType];
                qScale = tuneQScaleForZone(rce, qScale);
                qScale = x265_clip3(lqmin, lqmax, qScale);
            }

            if (!m_2pass || m_param->bliveVBV2pass || (m_2pass && m_param->rc.rateControlMode == X265_RC_CRF && m_param->rc.bEncFocusedFramesOnly))
            {
                /* clip qp to permissible range after vbv-lookahead estimation to avoid possible 
                 * mispredictions by initial frame size predictors */
                qScale = clipQscale(curFrame, rce, qScale);

                if (m_pred[m_predType].count == 1)
                    qScale = x265_clip3(lmin, lmax, qScale);
                m_lastQScaleFor[m_sliceType] = qScale;
            }

            if (m_bRcReConfig && m_param->rc.rateControlMode == X265_RC_ABR)
            {
                qScale = tuneQscaleToUpdatedBitrate(curFrame, qScale);
                rce->qpNoVbv = x265_qScale2qp(qScale);
                m_lastQScaleFor[m_sliceType] = qScale;
            }
        }

        if (m_2pass)
            rce->frameSizePlanned = qScale2bits(rce, qScale);
        else
            rce->frameSizePlanned = predictSize(&m_pred[m_predType], qScale, (double)m_currentSatd);

        /* Limit planned size by MinCR */
        if (m_isVbv)
            rce->frameSizePlanned = X265_MIN(rce->frameSizePlanned, rce->frameSizeMaximum);
        rce->frameSizeEstimated = rce->frameSizePlanned;

        rce->newQScale = qScale;
        if(rce->bLastMiniGopBFrame)
        {
            if (m_isFirstMiniGop && m_isGrainEnabled)
            {
                m_avgPFrameQp = (m_avgPFrameQp + rce->qpNoVbv) / 2;
                m_lastQScaleFor[P_SLICE] = x265_qp2qScale(m_avgPFrameQp);
            }
            m_isFirstMiniGop = false;
        }
        return qScale;
    }
    else
    {
        double abrBuffer = 2 * m_rateTolerance * m_bitrate;
        if (m_2pass && (m_param->rc.rateControlMode != X265_RC_CRF || !m_param->rc.bEncFocusedFramesOnly))
        {
            double lmin = m_lmin[m_sliceType];
            double lmax = m_lmax[m_sliceType];
            int64_t diff;
            if (!m_isVbv)
            {
                m_predictedBits = m_totalBits;
                if (rce->encodeOrder < m_param->frameNumThreads)
                    m_predictedBits += (int64_t)(rce->encodeOrder * m_bitrate / m_fps);
                else
                    m_predictedBits += (int64_t)(m_param->frameNumThreads * m_bitrate / m_fps);
            }
            /* Adjust ABR buffer based on distance to the end of the video. */
            const int64_t expectedBits = (int64_t)rce->expectedBits + m_expectedBitsOffset;
            if (m_numEntries > rce->encodeOrder)
            {
                const int64_t finalBits = (int64_t)m_rce2Pass[m_numEntries - 1].expectedBits + m_expectedBitsOffset;
                double videoPos = finalBits > 0 ? x265_clip3(0.0, 1.0, (double)expectedBits / finalBits) : 0.0;
                double scaleFactor = std::sqrt((1 - videoPos) * m_numEntries);
                abrBuffer *= 0.5 * X265_MAX(scaleFactor, 0.5);
            }
            diff = m_predictedBits - expectedBits;
            q = rce->newQScale;
            x265_zone* zone = getZone();
            if (zone)
            {
                if (zone->bForceQp)
                    q = x265_qp2qScale(zone->qp);
                else
                    q /= zone->bitrateFactor;
            }
            /*Existing ABR conformance check may not be valid with real time VBV*/
            if(!m_param->bliveVBV2pass)
                q /= x265_clip3(0.5, 2.0, (double)(abrBuffer - diff) / abrBuffer);
            if (m_expectedBitsSum > 0)
            {
                /* Adjust quant based on the difference between
                 * achieved and expected bitrate so far */
                double curTime = (double)rce->encodeOrder / m_numEntries;
                double w = x265_clip3(0.0, 1.0, curTime);
                q *= std::pow((double)m_totalBits / m_expectedBitsSum, w);
            }
            if (m_framesDone == 0 && m_param->rc.rateControlMode == X265_RC_ABR && m_isGrainEnabled)
                q = X265_MIN(x265_qp2qScale(ABR_INIT_QP_GRAIN_MAX), q);
            rce->qpNoVbv = x265_qScale2qp(q);
            if ((m_sliceType == I_SLICE && m_param->keyframeMax > 1
                && m_lastNonBPictType != I_SLICE && !m_isAbrReset) || (m_isNextGop && !m_framesDone))
                m_avgPFrameQp = 0;
            if (m_sliceType == P_SLICE)
            {
                m_avgPFrameQp = m_avgPFrameQp == 0 ? rce->qpNoVbv : m_avgPFrameQp;
                m_avgPFrameQp = (m_avgPFrameQp + rce->qpNoVbv) / 2;
            }

            /* Scenecut Aware QP offsets*/
            if (m_param->bEnableSceneCutAwareQp)
            {
                double qmin = m_lmin[m_sliceType];
                double qmax = m_lmax[m_sliceType];

                if (m_param->bEnableSceneCutAwareQp & FORWARD)
                    q = forwardMasking(curFrame, q);
                if (m_param->bEnableSceneCutAwareQp & BACKWARD)
                    q = backwardMasking(curFrame, q);

                q = x265_clip3(qmin, qmax, q);
                rce->qpNoVbv = x265_qScale2qp(q);
            }

            if (m_isVbv)
            {
                if (!m_param->bliveVBV2pass)
                {
                    /* Do not overflow vbv */
                    double expectedSize = qScale2bits(rce, q);
                    double expectedVbv = m_bufferFill + m_bufferRate - expectedSize;
                    double expectedFullness = rce->expectedVbv / m_bufferSize;
                    double qmax = q * (2 - expectedFullness);
                    double sizeConstraint = 1 + expectedFullness;
                    qmax = X265_MAX(qmax, rce->newQScale);
                    if (expectedFullness < .05)
                        qmax = lmax;
                    qmax = X265_MIN(qmax, lmax);
                    while (((expectedVbv < rce->expectedVbv / sizeConstraint) && (q < qmax)) ||
                        ((expectedVbv < 0) && (q < lmax)))
                    {
                        q *= 1.05;
                        expectedSize = qScale2bits(rce, q);
                        expectedVbv = m_bufferFill + m_bufferRate - expectedSize;
                    }
                }
                else
                {
                        /*  clip qp to permissible range after vbv-lookahead estimation to avoid possible
                        * mispredictions by Rate Control pass 1 statistics analysis */
                        q = clipQscale(curFrame, rce, q);
                }
            }

            q = x265_clip3(lmin, lmax, q);
        }
        else
        {
            /* 1pass ABR */

            /* Calculate the quantizer which would have produced the desired
             * average bitrate if it had been applied to all frames so far.
             * Then modulate that quant based on the current frame's complexity
             * relative to the average complexity so far (using the 2pass RCEQ).
             * Then bias the quant up or down if total size so far was far from
             * the target.
             * Result: Depending on the value of rate_tolerance, there is a
             * trade-off between quality and bitrate precision. But at large
             * tolerances, the bit distribution approaches that of 2pass. */

            double overflow = 1;
            double lqmin = m_lmin[m_sliceType];
            double lqmax = m_lmax[m_sliceType];
            m_shortTermCplxSum *= 0.5;
            m_shortTermCplxCount *= 0.5;
            m_shortTermCplxSum += m_currentSatd / (CLIP_DURATION(m_frameDuration) / BASE_FRAME_DURATION);
            m_shortTermCplxCount++;
            /* coeffBits to be used in 2-pass */
            rce->coeffBits = (int)m_currentSatd;
            rce->blurredComplexity = m_shortTermCplxSum / m_shortTermCplxCount;
            rce->mvBits = 0;
            rce->sliceType = m_sliceType;

            if (m_param->rc.rateControlMode == X265_RC_CRF)
            {
                if (m_param->bEnableSBRC)
                {
                    double rfConstant = m_param->rc.rfConstant;
                    if (m_currentSatd < rce->movingAvgSum)
                        rfConstant += 2;
                    double ipOffset = (curFrame->m_lowres.bScenecut ? m_ipOffset : m_ipOffset / 2.0);
                    rfConstant = (rce->sliceType == I_SLICE ? rfConstant - ipOffset :
                        (rce->sliceType == B_SLICE ? rfConstant + m_pbOffset : rfConstant));
                    double mbtree_offset = m_param->rc.cuTree ? (1.0 - m_param->rc.qCompress) * 13.5 : 0;
                    double qComp = (m_param->rc.cuTree && !m_param->rc.hevcAq) ? 0.99 : m_param->rc.qCompress;
                    m_rateFactorConstant = std::pow(m_currentSatd, 1.0 - qComp) /
                        x265_qp2qScale(rfConstant + mbtree_offset);
                }
                q = getQScale(rce, m_rateFactorConstant, qScaleMode);
                x265_zone* zone = getZone();
                if (zone)
                {
                    if (zone->bForceQp)
                        q = x265_qp2qScale(zone->qp);
                    else
                        q /= zone->bitrateFactor;
                }
            }
            else
            {
                if (!m_param->rc.bStatRead)
                    checkAndResetABR(rce, false);
                double initialQScale = getQScale(rce, m_wantedBitsWindow / m_cplxrSum, qScaleMode);
                x265_zone* zone = getZone();
                if (zone)
                {
                    if (zone->bForceQp)
                        initialQScale = x265_qp2qScale(zone->qp);
                    else
                        initialQScale /= zone->bitrateFactor;
                }
                double tunedQScale = tuneAbrQScaleFromFeedback(initialQScale);
                overflow = tunedQScale / initialQScale;
                q = (!m_partialResidualFrames || m_bRcReConfig) ? tunedQScale : initialQScale;
                bool isEncodeEnd = (m_param->totalFrames &&
                    m_framesDone > 0.75 * m_param->totalFrames) ? 1 : 0;
                bool isEncodeBeg = m_framesDone < (int)(m_fps + 0.5);
                if (m_isGrainEnabled)
                {
                    if(m_sliceType!= I_SLICE && m_framesDone && !isEncodeEnd &&
                        ((overflow < 1.05 && overflow > 0.95) || isEncodeBeg))
                    {
                        q = tuneQScaleForGrain(overflow);
                    }
                }
            }
            if ((m_sliceType == I_SLICE && m_param->keyframeMax > 1
                && m_lastNonBPictType != I_SLICE && !m_isAbrReset) || (m_isNextGop && !m_framesDone))
            {
                if (!m_param->rc.bStrictCbr)
                    q = x265_qp2qScale(m_accumPQp / m_accumPNorm);
                q /= std::fabs(m_param->rc.ipFactor);
                m_avgPFrameQp = 0;
            }
            else if (m_framesDone > 0)
            {
                if (m_param->rc.rateControlMode != X265_RC_CRF)
                {
                    lqmin = m_lastQScaleFor[m_sliceType] / m_lstep;
                    lqmax = m_lastQScaleFor[m_sliceType] * m_lstep;
                    if (!m_partialResidualFrames || m_isGrainEnabled || m_bRcReConfig)
                    {
                        if (overflow > 1.1 && m_framesDone > 3)
                            lqmax *= m_lstep;
                        else if (overflow < 0.9)
                            lqmin /= m_lstep;
                    }
                    q = x265_clip3(lqmin, lqmax, q);
                }
            }
            else if (m_qCompress != 1 && m_param->rc.rateControlMode == X265_RC_CRF)
            {
                q = x265_qp2qScale(CRF_INIT_QP) / std::fabs(m_param->rc.ipFactor);
            }
            else if (m_framesDone == 0 && !m_isVbv && m_param->rc.rateControlMode == X265_RC_ABR)
            {
                /* for ABR alone, clip the first I frame qp */
                lqmax = (m_isGrainEnabled && m_lstep) ? x265_qp2qScale(ABR_INIT_QP_GRAIN_MAX) :
                        x265_qp2qScale(ABR_INIT_QP_MAX);
                q = X265_MIN(lqmax, q);
            }
            q = x265_clip3(lqmin, lqmax, q);
            /* Set a min qp at scenechanges and transitions */
            if (m_isSceneTransition)
            {
                double minScenecutQscale = x265_qp2qScale(ABR_SCENECUT_INIT_QP_MIN);
                q = X265_MAX(minScenecutQscale, q);
                m_lastQScaleFor[P_SLICE] = X265_MAX(minScenecutQscale, m_lastQScaleFor[P_SLICE]);
            }
            if (m_param->bEnableSBRC)
                q = tuneQscaleForSBRC(curFrame, q);

            rce->qpNoVbv = x265_qScale2qp(q);
            if (m_sliceType == P_SLICE)
            {
                m_avgPFrameQp = m_avgPFrameQp == 0 ? rce->qpNoVbv : m_avgPFrameQp;
                m_avgPFrameQp = (m_avgPFrameQp + rce->qpNoVbv) / 2;
            }

            if (!m_param->bResetZoneConfig)
            {
                q = tuneQScaleForZone(rce, q);
                q = x265_clip3(lqmin, lqmax, q);
            }
            /* Scenecut Aware QP offsets*/
            if (m_param->bEnableSceneCutAwareQp)
            {
                double qmin = m_lmin[m_sliceType];
                double qmax = m_lmax[m_sliceType];

                if (m_param->bEnableSceneCutAwareQp & FORWARD)
                    q = forwardMasking(curFrame, q);
                if (m_param->bEnableSceneCutAwareQp & BACKWARD)
                    q = backwardMasking(curFrame, q);

                q = x265_clip3(qmin, qmax, q);
                rce->qpNoVbv = x265_qScale2qp(q);
            }
            q = clipQscale(curFrame, rce, q);

            if (m_bRcReConfig && m_param->rc.rateControlMode == X265_RC_ABR)
            {
                q = tuneQscaleToUpdatedBitrate(curFrame, q);
                rce->qpNoVbv = x265_qScale2qp(q);
            }

            if (m_2pass)
                rce->frameSizePlanned = qScale2bits(rce, q);
            else
                rce->frameSizePlanned = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);

            /*  clip qp to permissible range after vbv-lookahead estimation to avoid possible
             * mispredictions by initial frame size predictors, after each scenecut */
            bool isFrameAfterScenecut = m_sliceType!= I_SLICE && m_curSlice->m_refFrameList[0][0]->m_lowres.bScenecut;
            if (!m_2pass && m_isVbv && isFrameAfterScenecut)
                q = x265_clip3(lqmin, lqmax, q);
        }
        m_lastQScaleFor[m_sliceType] = q;
        if ((m_curSlice->m_poc == 0 || m_lastQScaleFor[P_SLICE] < q) && !(m_2pass && !m_isVbv))
            m_lastQScaleFor[P_SLICE] = q * std::fabs(m_param->rc.ipFactor);

        if (m_2pass)
            rce->frameSizePlanned = qScale2bits(rce, q);
        else
            rce->frameSizePlanned = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);

        /* Always use up the whole VBV in this case. */
        if (m_singleFrameVbv)
            rce->frameSizePlanned = m_bufferRate;
        /* Limit planned size by MinCR */
        if (m_isVbv)
            rce->frameSizePlanned = X265_MIN(rce->frameSizePlanned, rce->frameSizeMaximum);
        rce->frameSizeEstimated = rce->frameSizePlanned;
        rce->newQScale = q;
        return q;
    }
}

void RateControl::rateControlUpdateStats(RateControlEntry* rce)
{
    if (!m_param->rc.bStatWrite && !m_param->rc.bStatRead)
    {
        if (rce->sliceType == I_SLICE)
        {
            /* previous I still had a residual; roll it into the new loan */
            if (m_partialResidualFrames)
                rce->rowTotalBits += m_partialResidualCost * m_partialResidualFrames;
            if ((m_param->totalFrames != 0) && (m_amortizeFrames > (m_param->totalFrames - m_framesDone)))
            {
                m_amortizeFrames = 0;
                m_amortizeFraction = 0;
            }
            else
            {
                double depreciateRate = 1.1;
                m_amortizeFrames = (int)(m_amortizeFrames / depreciateRate);
                m_amortizeFraction /= depreciateRate;
                m_amortizeFrames = X265_MAX(m_amortizeFrames, MIN_AMORTIZE_FRAME);
                m_amortizeFraction = X265_MAX(m_amortizeFraction, MIN_AMORTIZE_FRACTION);
            }
            rce->amortizeFrames = m_amortizeFrames;
            rce->amortizeFraction = m_amortizeFraction;
            m_partialResidualFrames = X265_MIN((int)rce->amortizeFrames, m_param->keyframeMax);
            m_partialResidualCost = calcAmortizedResidualCost(rce->rowTotalBits, rce->amortizeFraction, m_partialResidualFrames);
            rce->rowTotalBits -= m_partialResidualCost * m_partialResidualFrames;
        }
        else if (m_partialResidualFrames)
        {
             rce->rowTotalBits += m_partialResidualCost;
             m_partialResidualFrames--;
        }
    }
    if (rce->sliceType != B_SLICE)
        rce->rowCplxrSum = rce->rowTotalBits * x265_qp2qScale(rce->qpaRc) / rce->qRceq;
    else
        rce->rowCplxrSum = rce->rowTotalBits * x265_qp2qScale(rce->qpaRc) / (rce->qRceq * std::fabs(m_param->rc.pbFactor));

    m_cplxrSum += rce->rowCplxrSum;
    m_totalBits.add(rce->rowTotalBits);

    /* do not allow the next frame to enter rateControlStart() until this
     * frame has updated its mid-frame statistics */
    if (m_param->rc.rateControlMode == X265_RC_ABR || m_isVbv)
    {
        m_startEndOrder.incr();

        if (rce->encodeOrder < m_param->frameNumThreads - 1)
            m_startEndOrder.incr(); // faked rateControlEnd calls for negative frames
    }
}

void RateControl::checkAndResetABR(RateControlEntry* rce, bool isFrameDone)
{
    double abrBuffer = 2 * m_rateTolerance * m_bitrate;

    // Check if current Slice is a scene cut that follows low detailed/blank frames
    if (rce->lastSatd > 4 * rce->movingAvgSum || rce->scenecut || rce->isFadeEnd)
    {
        if (!m_isAbrReset && rce->movingAvgSum > 0
            && (m_isPatternPresent || !m_param->bframes))
        {
            int pos = X265_MAX(m_sliderPos - m_param->frameNumThreads, 0);
            int64_t shrtTermWantedBits = (int64_t) (X265_MIN(pos, s_slidingWindowFrames) * m_bitrate * m_frameDuration);
            int64_t shrtTermTotalBitsSum = 0;
            // Reset ABR if prev frames are blank to prevent further sudden overflows/ high bit rate spikes.
            for (int i = 0; i < s_slidingWindowFrames ; i++)
                shrtTermTotalBitsSum += m_encodedBitsWindow[i];
            double underflow = (shrtTermTotalBitsSum - shrtTermWantedBits) / abrBuffer;
            const double epsilon = 0.0001f;
            if ((underflow < epsilon || rce->isFadeEnd) && !isFrameDone)
            {
                reset();
                // Reduce tune complexity factor for scenes that follow blank frames
                double tuneCplxFactor = (m_ncu > 3600 && m_param->rc.cuTree && !m_param->rc.hevcAq) ? 2.5 : m_param->rc.hevcAq ? 1.5 : m_isGrainEnabled ? 1.9 : 1.0;
                m_cplxrSum /= tuneCplxFactor;
                m_shortTermCplxSum = rce->lastSatd / (CLIP_DURATION(m_frameDuration) / BASE_FRAME_DURATION);
                m_shortTermCplxCount = 1;
                m_isAbrReset = true;
                m_lastAbrResetPoc = rce->poc;
            }
        }
        else if (m_isAbrReset && isFrameDone)
        {
            // Clear flag to reset ABR and continue as usual.
            m_isAbrReset = false;
        }
    }
}

void RateControl::hrdFullness(SEIBufferingPeriod *seiBP)
{
    const VUI* vui = &m_curSlice->m_sps->vuiParameters;
    const HRDInfo* hrd = &vui->hrdParameters;
    int num = 90000;
    int denom = hrd->bitRateValue << (hrd->bitRateScale + BR_SHIFT);
    int64_t cpbState = (int64_t)m_bufferFillFinal;
    int64_t cpbSize = (int64_t)hrd->cpbSizeValue << (hrd->cpbSizeScale + CPB_SHIFT);

    if (cpbState < 0 || cpbState > cpbSize)
    {
        x265_log(m_param, X265_LOG_WARNING, "CPB %s: %.0lf bits in a %.0lf-bit buffer\n",
                 cpbState < 0 ? "underflow" : "overflow", (float)cpbState, (float)cpbSize);
    }

    seiBP->m_initialCpbRemovalDelay = (uint32_t)(num * cpbState / denom);
    seiBP->m_initialCpbRemovalDelayOffset = (uint32_t)(num * cpbSize / denom - seiBP->m_initialCpbRemovalDelay);
}

void RateControl::updateVbvPlan(Encoder* enc)
{
    m_bufferFill = m_bufferFillFinal;
    enc->updateVbvPlan(this);
}

double RateControl::predictSize(Predictor *p, double q, double var)
{
    return (p->coeff * var + p->offset) / (q * p->count);
}

void RateControl::startSbrcSegment(const Frame& frame, RateControlEntry& rce)
{
    const int order = rce.encodeOrder;
    // Zonefile can change keyint in lookahead. Use the actual coded GOP's first picture.
    const int start = m_sbrcZoneCount ?
        (frame.m_lowres.bKeyframe || m_sbrcSegmentStart < 0 ? order : m_sbrcSegmentStart) :
        order - order % m_sbrcKeyint;
    rce.sbrcSegmentStart = start;
    if (start == m_sbrcSegmentStart)
        return;

    m_sbrcSegmentStart = start;
    m_sbrcSegmentFrames = m_sbrcKeyint;
    if (m_sbrcZoneCount)
    {
        const int* const first = m_sbrcZoneStarts.get();
        const int* const end = first + m_sbrcZoneCount;
        const int* const next = std::upper_bound(first, end, start);
        if (next != end)
            m_sbrcSegmentFrames = next == first ? X265_MIN(m_sbrcKeyint, *next - start) : *next - start;
        else if (m_param->totalFrames > start)
            m_sbrcSegmentFrames = m_param->totalFrames - start;
    }

    m_encodedSegmentBits = 0;
    m_segDur = 0;
    m_iBits = 0;
}

double RateControl::tuneQscaleForSBRC(Frame* curFrame, double q)
{
    const int order = curFrame->m_encodeOrder;
    const int offset = order - m_sbrcSegmentStart;
    const int segmentFrames = m_param->totalFrames > order ?
        X265_MIN(m_sbrcSegmentFrames, m_param->totalFrames - m_sbrcSegmentStart) : m_sbrcSegmentFrames;
    const int depth = X265_MIN(m_param->lookaheadDepth, segmentFrames - offset - 1);

    double pendingBits = 0;
    int pendingFrames = 0;
    bool hasEarlierI = m_iBits != 0;
    for (int i = 0; i < m_param->frameNumThreads; i++)
    {
        RateControlEntry& entry = m_top->m_frameEncoder[i]->m_rce;
        if (entry.isActive.load() && entry.sbrcSegmentStart == m_sbrcSegmentStart && entry.encodeOrder < order)
        {
            pendingBits += entry.frameSizePlanned;
            pendingFrames++;
            hasEarlierI |= entry.sliceType == I_SLICE;
        }
    }

    // Future pictures are in coding order and belong to this budget only up to the segment boundary.
    double futureBits = 0;
    int futureFrames = 0;
    for (; futureFrames < depth; futureFrames++)
    {
        int type = curFrame->m_lowres.plannedType[futureFrames];
        if (type == X265_TYPE_AUTO)
            break;
        int64_t satd = curFrame->m_lowres.plannedSatd[futureFrames] >> (X265_DEPTH - 8);
        int sliceType = IS_X265_TYPE_I(type) ? I_SLICE : IS_X265_TYPE_B(type) ? B_SLICE : P_SLICE;
        futureBits += predictSize(&m_pred[getPredictorType(type, sliceType)], 1.0, (double)satd);
    }

    // The predictions scale inversely with q while the completed and pending bit counts stay fixed.
    double currentBits = predictSize(&m_pred[m_predType], 1.0, (double)m_currentSatd);
    double segmentDuration = segmentFrames * m_frameDuration;
    double startedDuration = m_segDur + pendingFrames * m_frameDuration;
    double remainingDuration = X265_MAX(0.0, segmentDuration - startedDuration - (1 + futureFrames) * m_frameDuration);
    double remainingFrames = remainingDuration / m_frameDuration;
    double remainingBits = (futureFrames ? futureBits / futureFrames : currentBits) * remainingFrames;
    if (!hasEarlierI)
        remainingBits = X265_MAX(0.0, remainingBits - currentBits * remainingDuration);

    double allowedBits = m_vbvMaxRate * segmentDuration;
    if (segmentFrames == m_sbrcSegmentFrames && startedDuration < 0.2 * segmentDuration)
        allowedBits *= 2;

    double estimate = currentBits + futureBits + remainingBits;
    double maxQ = m_lmax[m_sliceType];
    for (int i = 0; i < 1000 && q < maxQ && m_encodedSegmentBits + pendingBits + estimate / q > allowedBits; i++)
        q = X265_MIN(maxQ, q * 1.01);
    return q;
}

double RateControl::tuneQscaleToUpdatedBitrate(Frame* curFrame, double q)
{
    const int depth = X265_MIN(18, m_param->lookaheadDepth);
    if (m_isVbv && m_currentSatd > 0 && curFrame)
    {
        for (int iterations = 0; iterations < 100; iterations++)
        {
            int i;
            double frameBitsTotal = m_fps * predictSize(&m_pred[m_predType], q, (double)m_currentSatd);
            for (i = 0; i < depth; i++)
            {
                int type = curFrame->m_lowres.plannedType[i];
                if (type == X265_TYPE_AUTO)
                    break;
                int64_t satd = curFrame->m_lowres.plannedSatd[i] >> (X265_DEPTH - 8);
                type = IS_X265_TYPE_I(curFrame->m_lowres.plannedType[i]) ? I_SLICE : IS_X265_TYPE_B(curFrame->m_lowres.plannedType[i]) ? B_SLICE : P_SLICE;
                int predType = getPredictorType(curFrame->m_lowres.plannedType[i], type);
                double curBits = m_fps * predictSize(&m_pred[predType], q, (double)satd);
                frameBitsTotal += curBits;
            }
            frameBitsTotal /= i + 1;
            double allowedSize = curFrame->m_targetBitrate * 1000.0;
            if (frameBitsTotal >= 1.1 * allowedSize)
                q = q * 1.1;
            else if (frameBitsTotal >= 1.05 * allowedSize)
                q = q * 1.05;
            else if (frameBitsTotal <= 0.9 * allowedSize)
                q = q / 1.1;
            else if (frameBitsTotal <= 0.95 * allowedSize)
                q = q / 1.05;
            else
                break;
        }
    }
    return q;
}

double RateControl::clipQscale(Frame* curFrame, RateControlEntry* rce, double q)
{
    // B-frames are not directly subject to VBV,
    // since they are controlled by referenced P-frames' QPs.
    double lmin = m_lmin[rce->sliceType];
    double lmax = m_lmax[rce->sliceType];
    double q0 = q;
    if (m_isVbv && m_currentSatd > 0 && curFrame)
    {
        if (m_param->lookaheadDepth || m_param->rc.cuTree ||
            (m_param->scenecutThreshold || m_param->bHistBasedSceneCut) ||
            (m_param->bFrameAdaptive && m_param->bframes))
        {
           /* Lookahead VBV: If lookahead is done, raise the quantizer as necessary
            * such that no frames in the lookahead overflow and such that the buffer
            * is in a reasonable state by the end of the lookahead. */
            int loopTerminate = 0;
            /* Avoid an infinite loop. */
            for (int iterations = 0; iterations < 1000 && loopTerminate != 3; iterations++)
            {
                double frameQ[3];
                double curBits;
                curBits = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);
                double bufferFillCur = m_bufferFill - curBits;
                double targetFill;
                double totalDuration = m_frameDuration;
                frameQ[P_SLICE] = m_sliceType == I_SLICE ? q * m_param->rc.ipFactor : (m_sliceType == B_SLICE ? q / m_param->rc.pbFactor : q);
                frameQ[B_SLICE] = frameQ[P_SLICE] * m_param->rc.pbFactor;
                frameQ[I_SLICE] = frameQ[P_SLICE] / m_param->rc.ipFactor;
                /* Loop over the planned future frames. */
                bool iter = true;
                for (int j = 0; bufferFillCur >= 0 && iter ; j++)
                {
                    int type = curFrame->m_lowres.plannedType[j];
                    if (type == X265_TYPE_AUTO || totalDuration >= 1.0)
                        break;
                    totalDuration += m_frameDuration;
                    double wantedFrameSize = ((m_bRcReConfig && m_param->rc.rateControlMode == X265_RC_ABR) ?
                        curFrame->m_targetBitrate * 1000 : m_vbvMaxRate) * m_frameDuration;
                    if (bufferFillCur + wantedFrameSize <= m_bufferSize)
                        bufferFillCur += wantedFrameSize;
                    int64_t satd = curFrame->m_lowres.plannedSatd[j] >> (X265_DEPTH - 8);
                    type = IS_X265_TYPE_I(type) ? I_SLICE : IS_X265_TYPE_B(type) ? B_SLICE : P_SLICE;
                    int predType = getPredictorType(curFrame->m_lowres.plannedType[j], type);
                    curBits = predictSize(&m_pred[predType], frameQ[type], (double)satd);
                    bufferFillCur -= curBits;
                    if (!m_param->bResetZoneConfig && ((uint64_t)j == (m_param->reconfigWindowSize - 1)))
                        iter = false;
                }
                if (rce->vbvEndAdj)
                {
                    bool loopBreak = false;
                    double bufferDiff = m_param->vbvBufferEnd - (m_bufferFill / m_bufferSize);
                        if (rce->remainingVbvEndFrames > 0) {
                             rce->targetFill = m_bufferFill + m_bufferSize * (bufferDiff / (double)(rce->remainingVbvEndFrames));
                        }
                        else
                             rce->targetFill = m_bufferFill + m_bufferSize * bufferDiff;
                        if (bufferFillCur < rce->targetFill)
                    {
                        q *= 1.01;
                        loopTerminate |= 1;
                        loopBreak = true;
                    }
                    if (bufferFillCur > m_param->vbvBufferEnd * m_bufferSize)
                    {
                        q /= 1.01;
                        loopTerminate |= 2;
                        loopBreak = true;
                    }
                    if (!loopBreak)
                        break;
                }
                else
                {
                    /* Try to get the buffer at least 50% filled, but don't set an impossible goal. */
                    double finalDur = 1;
                    if (m_param->rc.bStrictCbr)
                    {
                        finalDur = x265_clip3(0.4, 1.0, totalDuration);
                    }
                    targetFill = X265_MIN(m_bufferFill + totalDuration * m_vbvMaxRate * 0.5, m_bufferSize * (m_minBufferFill * finalDur));
                    if (bufferFillCur < targetFill)
                    {
                        q *= 1.01;
                        loopTerminate |= 1;
                        continue;
                    }
                    /* Try to get the buffer not more than 80% filled, but don't set an impossible goal. */

                    targetFill = x265_clip3(m_bufferSize * (1 - m_maxBufferFill * finalDur), m_bufferSize, m_bufferFill - totalDuration * m_vbvMaxRate * 0.5);
                    if ((m_isCbr || m_2pass) && bufferFillCur > targetFill && !m_isSceneTransition)
                    {
                        q /= 1.01;
                        loopTerminate |= 2;
                        continue;
                    }
                    break;
                }
            }
            q = X265_MAX(q0 / 2, q);
        }
        else
        {
            /* Fallback to old purely-reactive algorithm: no lookahead. */
            if ((m_sliceType == P_SLICE || m_sliceType == B_SLICE ||
                    (m_sliceType == I_SLICE && m_lastNonBPictType == I_SLICE)) &&
                m_bufferFill / m_bufferSize < m_minBufferFill)
            {
                q /= x265_clip3(0.5, 1.0, 2.0 * m_bufferFill / m_bufferSize);
            }
            // Now a hard threshold to make sure the frame fits in VBV.
            // This one is mostly for I-frames.
            double bits = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);

            // For small VBVs, allow the frame to use up the entire VBV.
            double maxFillFactor;
            maxFillFactor = m_bufferSize >= 5 * m_bufferRate ? 2 : 1;
            // For single-frame VBVs, request that the frame use up the entire VBV.
            double minFillFactor = m_singleFrameVbv ? 1 : 2;

            for (int iterations = 0; iterations < 10; iterations++)
            {
                double qf = 1.0;
                if (bits > m_bufferFill / maxFillFactor)
                    qf = x265_clip3(0.2, 1.0, m_bufferFill / (maxFillFactor * bits));
                q /= qf;
                bits *= qf;
                if (bits < m_bufferRate / minFillFactor)
                    q *= bits * minFillFactor / m_bufferRate;
                bits = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);
            }

            q = X265_MAX(q0, q);
        }

        /* Apply MinCR restrictions */
        double pbits = predictSize(&m_pred[m_predType], q, (double)m_currentSatd);
        if (pbits > rce->frameSizeMaximum)
            q *= pbits / rce->frameSizeMaximum;
        /* To detect frames that are more complex in SATD costs compared to prev window, yet 
         * lookahead vbv reduces its qscale by half its value. Be on safer side and avoid drastic 
         * qscale reductions for frames high in complexity */
        bool mispredCheck = rce->movingAvgSum && m_currentSatd >= rce->movingAvgSum && q <= q0 / 2;
        if (!m_isCbr || ((m_isAbr || m_2pass) && mispredCheck))
            q = X265_MAX(q0, q);

        if (m_rateFactorMaxIncrement)
        {
            double qpNoVbv = x265_qScale2qp(q0);
            double qmax = X265_MIN(lmax,x265_qp2qScale(qpNoVbv + m_rateFactorMaxIncrement));
            return x265_clip3(lmin, qmax, q);
        }
    }
    if (!curFrame && m_2pass)
    {
        double min = std::log(lmin);
        double max = std::log(lmax);
        q = (std::log(q) - min) / (max - min) - 0.5;
        q = 1.0 / (1.0 + std::exp(-4 * q));
        q = q*(max - min) + min;
        return std::exp(q);
    }
    return x265_clip3(lmin, lmax, q);
}

double RateControl::predictRowsSizeSum(Frame* curFrame, RateControlEntry* rce, double qpVbv, int32_t& encodedBitsSoFar)
{
    uint32_t rowSatdCostSoFar = 0, totalSatdBits = 0;
    encodedBitsSoFar = 0;

    double qScale = x265_qp2qScale(qpVbv);
    FrameData& curEncData = *curFrame->m_encData;
    int picType = curEncData.m_slice->m_sliceType;
    Frame* refFrame = curEncData.m_slice->m_refFrameList[0][0];

    uint32_t maxRows = curEncData.m_slice->m_sps->numCuInHeight;
    uint32_t maxCols = curEncData.m_slice->m_sps->numCuInWidth;

    for (uint32_t row = 0; row < maxRows; row++)
    {
        encodedBitsSoFar += curEncData.m_rowStat[row].encodedBits;
        rowSatdCostSoFar = curEncData.m_rowStat[row].rowSatd;
        uint32_t satdCostForPendingCus = curEncData.m_rowStat[row].satdForVbv - rowSatdCostSoFar;
        satdCostForPendingCus >>= X265_DEPTH - 8;
        if (satdCostForPendingCus  > 0)
        {
            double pred_s = predictSize(rce->rowPred[0], qScale, satdCostForPendingCus);
            uint32_t refRowSatdCost = 0, refRowBits = 0, intraCostForPendingCus = 0;
            double refQScale = 0;

            if (picType != I_SLICE && !rce->rowVbv.constVbv)
            {
                FrameData& refEncData = *refFrame->m_encData;
                uint32_t endCuAddr = maxCols * (row + 1);
                uint32_t startCuAddr = curEncData.m_rowStat[row].numEncodedCUs;
                if (startCuAddr)
                {
                    for (uint32_t cuAddr = startCuAddr + 1 ; cuAddr < endCuAddr; cuAddr++)
                    {
                        refRowSatdCost += refEncData.m_cuStat[cuAddr].vbvCost;
                        refRowBits += refEncData.m_cuStat[cuAddr].totalBits;
                    }
                }
                else
                {
                    refRowBits = refEncData.m_rowStat[row].encodedBits;
                    refRowSatdCost = refEncData.m_rowStat[row].satdForVbv;
                }

                refRowSatdCost >>= X265_DEPTH - 8;
                refQScale = refEncData.m_rowStat[row].rowQpScale;
            }

            if (picType == I_SLICE || qScale >= refQScale)
            {
                if (picType == P_SLICE 
                    && refFrame 
                    && refFrame->m_encData->m_slice->m_sliceType == picType
                    && refQScale > 0
                    && refRowBits > 0
                    && !rce->rowVbv.constVbv)
                {
                    if (std::abs((int32_t)(refRowSatdCost - satdCostForPendingCus)) < (int32_t)satdCostForPendingCus / 2)
                    {
                        double predTotal = refRowBits * satdCostForPendingCus / refRowSatdCost * refQScale / qScale;
                        totalSatdBits += (int32_t)((pred_s + predTotal) * 0.5);
                        continue;
                    }
                }
                totalSatdBits += (int32_t)pred_s;
            }
            else if (picType == P_SLICE)
            {
                intraCostForPendingCus = curEncData.m_rowStat[row].intraSatdForVbv - curEncData.m_rowStat[row].rowIntraSatd;
                intraCostForPendingCus >>= X265_DEPTH - 8;
                /* Our QP is lower than the reference! */
                double pred_intra = predictSize(rce->rowPred[1], qScale, intraCostForPendingCus);
                /* Sum: better to overestimate than underestimate by using only one of the two predictors. */
                totalSatdBits += (int32_t)(pred_intra + pred_s);
            }
            else
                totalSatdBits += (int32_t)pred_s;
        }
    }

    return totalSatdBits + encodedBitsSoFar;
}

int RateControl::rowVbvRateControl(Frame* curFrame, uint32_t row, RateControlEntry* rce, double& qpVbv, uint32_t* m_sliceBaseRow, uint32_t sliceId)
{
    const RowVbvConfig& cfg = rce->rowVbv;
    FrameData& curEncData = *curFrame->m_encData;
    double qScaleVbv = x265_qp2qScale(qpVbv);
    uint64_t rowSatdCost = curEncData.m_rowStat[row].rowSatd;
    double encodedBits = curEncData.m_rowStat[row].encodedBits;

    rowSatdCost >>= X265_DEPTH - 8;
    updatePredictor(rce->rowPred[0], qScaleVbv, (double)rowSatdCost, encodedBits);
    if (curEncData.m_slice->m_sliceType != I_SLICE && !cfg.constVbv)
    {
        Frame* refFrame = curEncData.m_slice->m_refFrameList[0][0];
        if (qpVbv < refFrame->m_encData->m_rowStat[row].rowQp)
        {
            uint64_t intraRowSatdCost = curEncData.m_rowStat[row].rowIntraSatd;
            intraRowSatdCost >>= X265_DEPTH - 8;
            updatePredictor(rce->rowPred[1], qScaleVbv, (double)intraRowSatdCost, encodedBits);
        }
    }

    int canReencodeRow = 1;
    /* tweak quality based on difference from predicted size */
    double prevRowQp = qpVbv;
    double qpAbsoluteMax = cfg.qpMax;
    double qpAbsoluteMin = cfg.qpMin;
    if (cfg.rateFactorMaxIncrement)
        qpAbsoluteMax = X265_MIN(qpAbsoluteMax, rce->qpNoVbv + cfg.rateFactorMaxIncrement);

    if (cfg.rateFactorMaxDecrement)
        qpAbsoluteMin = X265_MAX(qpAbsoluteMin, rce->qpNoVbv - cfg.rateFactorMaxDecrement);

    double qpMax = X265_MIN(prevRowQp + cfg.qpStep, qpAbsoluteMax);
    double qpMin = X265_MAX(prevRowQp - cfg.qpStep, qpAbsoluteMin);
    double stepSize = 0.5;
    double bufferLeftPlanned = rce->bufferFill - rce->frameSizePlanned;

    const SPS& sps = *curEncData.m_slice->m_sps;
    double maxFrameError = X265_MAX(0.05, 1.0 / sps.numCuInHeight);

    if (row < m_sliceBaseRow[sliceId + 1] - 1)
    {
        /* More threads means we have to be more cautious in letting ratecontrol use up extra bits. */
        double rcTol = bufferLeftPlanned / m_frameNumThreads * m_rateTolerance;
        int32_t encodedBitsSoFar = 0;
        double accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
        double vbvEndBias = 0.95;

        /* * Don't increase the row QPs until a sufficent amount of the bits of
         * the frame have been processed, in case a flat area at the top of the
         * frame was measured inaccurately. */
        if (encodedBitsSoFar < 0.05f * rce->frameSizePlanned)
            qpMax = qpAbsoluteMax = prevRowQp;

        if (rce->sliceType != I_SLICE || (cfg.strictCbr && rce->poc > 0))
            rcTol *= 0.5;

        if (!cfg.cbr)
            qpMin = X265_MAX(qpMin, rce->qpNoVbv);

        double wantedBits;
        double totalBits;
        wantedBits = m_wantedBitsWindow;
        totalBits = (double)(int64_t)m_totalBits;
        double totalBitsNeeded = wantedBits;
        if (cfg.totalFrames)
            totalBitsNeeded = (cfg.totalFrames * cfg.bitrate) / m_fps;
        double abrOvershoot = (accFrameBits + totalBits - wantedBits) / totalBitsNeeded;

        while (qpVbv < qpMax
               && (((accFrameBits > rce->frameSizePlanned + rcTol) ||
                   (rce->bufferFill - accFrameBits < bufferLeftPlanned * 0.5) ||
                   (accFrameBits > rce->frameSizePlanned && qpVbv < rce->qpNoVbv) ||
                   (rce->vbvEndAdj && ((rce->bufferFill - accFrameBits) < (rce->targetFill * vbvEndBias))))
                   && (!cfg.strictCbr ? 1 : abrOvershoot > 0.1)))
        {
            qpVbv += stepSize;
            accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
            abrOvershoot = (accFrameBits + totalBits - wantedBits) / totalBitsNeeded;
        }

        double row0Qp = curEncData.m_rowStat[0].rowQp;
        while (qpVbv > qpMin
               && (qpVbv > row0Qp || cfg.singleFrameVbv)
               && (((accFrameBits < rce->frameSizePlanned * 0.8f && qpVbv <= prevRowQp)
                   || accFrameBits < (rce->bufferFill - cfg.bufferSize + rce->bufferRate) * 1.1
                   || (rce->vbvEndAdj && ((rce->bufferFill - accFrameBits) > (rce->targetFill * vbvEndBias))))
                   && (!cfg.strictCbr ? 1 : abrOvershoot < 0)))
        {
            qpVbv -= stepSize;
            accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
            abrOvershoot = (accFrameBits + totalBits - wantedBits) / totalBitsNeeded;
        }

        if (cfg.strictCbr && cfg.totalFrames)
        {
            double timeDone = (double)m_framesDone.load(std::memory_order_relaxed) / cfg.totalFrames;
            while (qpVbv < qpMax && (qpVbv < rce->qpNoVbv + (cfg.qpStep * timeDone)) &&
                   (timeDone > 0.75 && abrOvershoot > 0))
            {
                qpVbv += stepSize;
                accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
                abrOvershoot = (accFrameBits + totalBits - wantedBits) / totalBitsNeeded;
            }
            if (qpVbv > curEncData.m_rowStat[0].rowQp &&
                abrOvershoot < -0.1 && timeDone > 0.5 && accFrameBits < rce->frameSizePlanned - rcTol)
            {
                qpVbv -= stepSize;
                accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
            }
        }

        /* avoid VBV underflow or MinCr violation */
        while ((qpVbv < qpAbsoluteMax)
               && ((rce->bufferFill - accFrameBits < rce->bufferRate * maxFrameError) ||
                   (rce->frameSizeMaximum - accFrameBits < rce->frameSizeMaximum * maxFrameError)))
        {
            qpVbv += stepSize;
            accFrameBits = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);
        }

        rce->frameSizeEstimated = accFrameBits;
        /* If the current row was large enough to cause a large QP jump, try re-encoding it. */
        if (qpVbv > qpMax && prevRowQp < qpMax && canReencodeRow)
        {
            /* Bump QP to halfway in between... close enough. */
            qpVbv = x265_clip3(prevRowQp + 1.0f, qpMax, (prevRowQp + qpVbv) * 0.5);
            return -1;
        }

        if (cfg.minCrf)
        {
            if (qpVbv < qpMin && prevRowQp > qpMin && canReencodeRow)
            {
                qpVbv = x265_clip3(qpMin, prevRowQp, (prevRowQp + qpVbv) * 0.5);
                return -1;
            }
        }
    }
    else
    {
        int32_t encodedBitsSoFar = 0;
        rce->frameSizeEstimated = predictRowsSizeSum(curFrame, rce, qpVbv, encodedBitsSoFar);

        /* Last-ditch attempt: if the last row of the frame underflowed the VBV,
         * try again. */
        if ((rce->frameSizeEstimated > (rce->bufferFill - rce->bufferRate * maxFrameError) &&
             qpVbv < qpMax && canReencodeRow))
        {
            qpVbv = qpMax;
            return -1;
        }
    }
    return 0;
}

/* modify the bitrate curve from pass1 for one frame */
double RateControl::getQScale(RateControlEntry *rce, double rateFactor)
{
    return getQScale(rce, rateFactor, resolveQScaleMode(*m_param, m_param->rc.qScaleMode));
}

double RateControl::getQScale(RateControlEntry *rce, double rateFactor, int mode)
{
    // The estimates use the configured qcomp even when CU-tree sets m_qCompress to 1.
    const double exponent = 1 - m_param->rc.qCompress;
    double q;

    if (mode == 2)
        q = std::pow(rce->blurredComplexity, exponent);
    else
    {
        // Scale and units are obtained from rateNum and rateDenom for videos with fixed frame rates.
        double timescale = (double)m_param->fpsDenom / (2.0 * m_param->fpsNum);
        q = std::pow(BASE_FRAME_DURATION / CLIP_DURATION(2 * timescale), exponent);
        if (mode == 3 || mode == 4)
        {
            const double complexityQScale = std::pow(rce->blurredComplexity, exponent);
            q = mode == 3 ? X265_MIN(q, complexityQScale) : X265_MAX(q, complexityQScale);
        }
    }

    // avoid NaN's in the Rceq
    if (rce->coeffBits + rce->mvBits == 0)
        q = m_lastQScaleFor[rce->sliceType];
    else
    {
        m_lastRceq = q;
        q /= rateFactor;
    }

    return q;
}

void RateControl::updatePredictor(Predictor *p, double q, double var, double bits)
{
    if (var < 10)
        return;
    const double range = 2;
    double old_coeff = p->coeff / p->count;
    double old_offset = p->offset / p->count;
    double new_coeff = X265_MAX((bits * q - old_offset) / var, p->coeffMin );
    double new_coeff_clipped = x265_clip3(old_coeff / range, old_coeff * range, new_coeff);
    double new_offset = bits * q - new_coeff_clipped * var;
    if (new_offset >= 0)
        new_coeff = new_coeff_clipped;
    else
        new_offset = 0;
    p->count  *= p->decay;
    p->coeff  *= p->decay;
    p->offset *= p->decay;
    p->count++;
    p->coeff  += new_coeff;
    p->offset += new_offset;
}

int RateControl::updateVbv(int64_t bits, RateControlEntry* rce)
{
    int predType = rce->sliceType;
    int filler = 0;
    double bufferBits;
    predType = rce->sliceType == B_SLICE && rce->keptAsRef ? 3 : predType;
    if (rce->lastSatd >= m_ncu && rce->encodeOrder >= m_lastPredictorReset)
        updatePredictor(&m_pred[predType], x265_qp2qScale(rce->qpaRc), (double)rce->lastSatd, (double)bits);
    if (!m_isVbv)
        return 0;

    m_bufferFillFinal = double(m_bufferFillFinal) - bits;

    if (m_bufferFillFinal < 0)
        x265_log(m_param, X265_LOG_WARNING, "poc:%d, VBV underflow (%.0f bits)\n", rce->poc, (double)m_bufferFillFinal);

    m_bufferFillFinal = X265_MAX(double(m_bufferFillFinal), 0.0);
    m_bufferFillFinal = double(m_bufferFillFinal) + rce->bufferRate;
    if (m_param->csvLogLevel >= 2)
        m_unclippedBufferFillFinal = m_bufferFillFinal;

    if (rce->rowVbv.strictCbr)
    {
        if (m_bufferFillFinal > rce->rowVbv.bufferSize)
        {
            filler = (int)(m_bufferFillFinal - rce->rowVbv.bufferSize);
            filler += FILLER_OVERHEAD * 8;
        }
        m_bufferFillFinal = double(m_bufferFillFinal) - filler;
        bufferBits = X265_MIN(bits + filler + m_bufferExcess, rce->bufferRate);
        m_bufferExcess = X265_MAX(m_bufferExcess - bufferBits + bits + filler, 0);
        m_bufferFillActual = double(m_bufferFillActual) + bufferBits - bits - filler;
    }
    else
    {
        m_bufferFillFinal = X265_MIN(double(m_bufferFillFinal), rce->rowVbv.bufferSize);
        bufferBits = X265_MIN(bits + m_bufferExcess, rce->bufferRate);
        m_bufferExcess = X265_MAX(m_bufferExcess - bufferBits + bits, 0);
        m_bufferFillActual = double(m_bufferFillActual) + bufferBits - bits;
        m_bufferFillActual = X265_MIN(double(m_bufferFillActual), rce->rowVbv.bufferSize);
    }
    return filler;
}

/* After encoding one frame, update rate control state */
int RateControl::rateControlEnd(Frame* curFrame, int64_t bits, RateControlEntry* rce, int *filler)
{
    int orderValue = m_startEndOrder.get();
    int endOrdinal = (rce->encodeOrder + m_frameNumThreads) * 2 - 1;
    while (orderValue < endOrdinal && !m_bTerminated.load())
    {
        /* no more frames are being encoded, so fake the start event if we would
         * have blocked on it. Note that this does not enforce rateControlEnd()
         * ordering during flush, but this has no impact on the outputs */
        int finalFrameCount = m_finalFrameCount.get();
        if (finalFrameCount && orderValue >= 2 * finalFrameCount)
            break;
        orderValue = m_startEndOrder.waitForChange(orderValue);
    }

    ScopedSpinLock lock(m_rateControlLock);
    FrameData& curEncData = *curFrame->m_encData;
    int64_t actualBits = bits;
    Slice *slice = curEncData.m_slice;
    const bool currentZoneHistory = rce->encodeOrder >= m_zoneResetOrder;

    if (rce->usesAq || m_isVbv)
    {
        if (m_isVbv && !(m_2pass && m_param->rc.rateControlMode == X265_RC_CRF && !m_param->rc.bEncFocusedFramesOnly))
        {
            double avgQpRc = 0;
            /* determine avg QP decided by VBV rate control */
            for (uint32_t i = 0; i < slice->m_sps->numCuInHeight; i++)
                avgQpRc += curEncData.m_rowStat[i].sumQpRc;

            avgQpRc /= slice->m_sps->numCUsInFrame;
            curEncData.m_avgQpRc = x265_clip3(rce->rowVbv.qpMin, rce->rowVbv.qpMax, avgQpRc);
            rce->qpaRc = curEncData.m_avgQpRc;
        }

        if (rce->usesAq)
        {
            double avgQpAq = 0;
            /* determine actual avg encoded QP, after AQ/cutree/distortion adjustments */
            for (uint32_t i = 0; i < slice->m_sps->numCuInHeight; i++)
                avgQpAq += curEncData.m_rowStat[i].sumQpAq;

            avgQpAq /= (slice->m_sps->numCUsInFrame * m_param->num4x4Partitions);
            curEncData.m_avgQpAq = avgQpAq;
        }
        else
            curEncData.m_avgQpAq = curEncData.m_avgQpRc;
    }

    if (m_isAbr && currentZoneHistory)
    {
        if (m_param->rc.rateControlMode == X265_RC_ABR && !m_param->rc.bStatRead)
            checkAndResetABR(rce, true);
    }
    if (m_param->rc.rateControlMode == X265_RC_CRF)
    {
        double crfVal, qpRef = curEncData.m_avgQpRc;

        bool is2passCrfChange = false;
        if (m_2pass && !m_param->rc.bEncFocusedFramesOnly)
        {
            if (std::fabs(curEncData.m_avgQpRc - rce->qpPrev) > 0.1)
            {
                qpRef = rce->qpPrev;
                is2passCrfChange = true;
            }
        }
        if (is2passCrfChange || std::fabs(qpRef - rce->qpNoVbv) > 0.5)
        {
            double crfFactor = rce->qRceq /x265_qp2qScale(qpRef);
            double baseCplx = m_ncu * (m_param->bframes ? 120 : 80);
            double mbtree_offset = m_param->rc.cuTree ? (1.0 - m_param->rc.qCompress) * 13.5 : 0;
            crfVal = x265_qScale2qp(std::pow(baseCplx, 1 - m_qCompress) / crfFactor) - mbtree_offset;
        }
        else
            crfVal = rce->reportedCrf;

        curEncData.m_rateFactor = crfVal;
    }

    if (m_isAbr && !m_isAbrReset && currentZoneHistory)
    {
        /* amortize part of each I slice over the next several frames, up to
         * keyint-max, to avoid over-compensating for the large I slice cost */
        if (!m_param->rc.bStatWrite && !m_param->rc.bStatRead)
        {
            if (rce->sliceType == I_SLICE)
            {
                /* previous I still had a residual; roll it into the new loan */
                if (m_residualFrames)
                    bits += m_residualCost * m_residualFrames;
                m_residualFrames = X265_MIN((int)rce->amortizeFrames, m_param->keyframeMax);
                m_residualCost = calcAmortizedResidualCost(bits, rce->amortizeFraction, m_residualFrames);
                bits -= m_residualCost * m_residualFrames;
            }
            else if (m_residualFrames)
            {
                bits += m_residualCost;
                m_residualFrames--;
            }
        }
        if (rce->sliceType != B_SLICE)
        {
            /* The factor 1.5 is to tune up the actual bits, otherwise the cplxrSum is scaled too low
                * to improve short term compensation for next frame. */
            m_cplxrSum += (bits * x265_qp2qScale(rce->qpaRc) / rce->qRceq) - (rce->rowCplxrSum);
        }
        else
        {
            /* Depends on the fact that B-frame's QP is an offset from the following P-frame's.
                * Not perfectly accurate with B-refs, but good enough. */
            m_cplxrSum += (bits * x265_qp2qScale(rce->qpaRc) / (rce->qRceq * std::fabs(m_param->rc.pbFactor))) - (rce->rowCplxrSum);
        }
        m_wantedBitsWindow = double(m_wantedBitsWindow) + m_frameDuration * rce->targetBitrate;
        m_totalBits.add(bits - rce->rowTotalBits);
        m_encodedBits += actualBits;
        int pos = m_sliderPos - m_param->frameNumThreads;
        if (pos >= 0)
            m_encodedBitsWindow[pos % s_slidingWindowFrames] = actualBits;
        if(rce->sliceType != I_SLICE)
        {
            int qp = int (rce->qpaRc + 0.5);
            m_qpToEncodedBits[qp] =  m_qpToEncodedBits[qp] == 0 ? actualBits : (m_qpToEncodedBits[qp] + actualBits) * 0.5;
        }
        snapshotAbrState(*curFrame->m_rcData);
    }

    if (m_2pass)
    {
        m_expectedBitsSum += qScale2bits(rce, x265_qp2qScale(rce->newQp));
        m_totalBits.add(bits - rce->rowTotalBits);
    }

    if (m_isVbv)
    {
        *filler = updateVbv(actualBits, rce);

        curFrame->m_rcData->bufferFillFinal = m_bufferFillFinal;
        for (int i = 0; i < 4; i++)
        {
            curFrame->m_rcData->coeff[i] = m_pred[i].coeff;
            curFrame->m_rcData->count[i] = m_pred[i].count;
            curFrame->m_rcData->offset[i] = m_pred[i].offset;
        }
        if (m_param->bEmitHRDSEI)
        {
            const VUI *vui = &curEncData.m_slice->m_sps->vuiParameters;
            const HRDInfo *hrd = &vui->hrdParameters;
            const TimingInfo *time = &vui->timingInfo;
            if (!curFrame->m_poc)
            {
                // first access unit initializes the HRD
                rce->hrdTiming->cpbInitialAT = 0;
                rce->hrdTiming->cpbRemovalTime = m_nominalRemovalTime = (double)m_bufPeriodSEI.m_initialCpbRemovalDelay / 90000;
            }
            else
            {
                rce->hrdTiming->cpbRemovalTime = m_nominalRemovalTime + (double)rce->picTimingSEI->m_auCpbRemovalDelay * time->numUnitsInTick / time->timeScale;
                double cpbEarliestAT = rce->hrdTiming->cpbRemovalTime - (double)m_bufPeriodSEI.m_initialCpbRemovalDelay / 90000;
                if (!curFrame->m_lowres.bKeyframe)
                    cpbEarliestAT -= (double)m_bufPeriodSEI.m_initialCpbRemovalDelayOffset / 90000;

                rce->hrdTiming->cpbInitialAT = hrd->cbrFlag ? m_prevCpbFinalAT : X265_MAX(m_prevCpbFinalAT, cpbEarliestAT);
            }
            int filler_bits = *filler ? (*filler - START_CODE_OVERHEAD * 8)  : 0; 
            uint32_t cpbsizeUnscale = hrd->cpbSizeValue << (hrd->cpbSizeScale + CPB_SHIFT);
            rce->hrdTiming->cpbFinalAT = m_prevCpbFinalAT = rce->hrdTiming->cpbInitialAT + (actualBits + filler_bits)/ cpbsizeUnscale;
            rce->hrdTiming->dpbOutputTime = (double)rce->picTimingSEI->m_picDpbOutputDelay * time->numUnitsInTick / time->timeScale + rce->hrdTiming->cpbRemovalTime;
        }
    }
    if (rce->sbrcSegmentStart >= 0 && rce->sbrcSegmentStart == m_sbrcSegmentStart)
    {
        m_encodedSegmentBits += actualBits;
        m_segDur += m_frameDuration;
        if (rce->sliceType == I_SLICE)
            m_iBits = actualBits;
    }
    rce->isActive.store(false);
    // Allow rateControlStart of next frame only when rateControlEnd of previous frame is over
    m_startEndOrder.incr();
    return 0;
}

void RateControl::snapshotAbrState(RcStats& stats) const
{
    stats.wantedBitsWindow = m_wantedBitsWindow;
    stats.cplxrSum = m_cplxrSum;
    stats.totalBits = m_totalBits;
    stats.encodedBits = m_encodedBits;
}

/* called to write out the rate control frame stats info in multipass encodes */
int RateControl::writeRateControlFrameStats(Frame* curFrame, RateControlEntry* rce)
{
    if (m_statsClosed)
    {
        x265_log(m_baseParam, X265_LOG_ERROR, "cannot write frame stats after finalizing the stats file\n");
        return 1;
    }

    auto failStatsWrite = [this](FILE*& file, const char* logName)
    {
        if (file)
        {
            bool closeFailed = ferror(file) != 0;
            if (fclose(file))
                closeFailed = true;
            if (closeFailed)
                x265_log_file(m_param, X265_LOG_WARNING, "failed to close %s after write failure\n", logName);
            file = nullptr;
        }
    };

    FrameData& curEncData = *curFrame->m_encData;    
    int ncu = (m_param->rc.qgSize == 8) ? m_ncu * 4 : m_ncu;
    char cType = rce->sliceType == I_SLICE ? (curFrame->m_lowres.sliceType == X265_TYPE_IDR ? 'I' : 'i')
        : rce->sliceType == P_SLICE ? 'P'
        : IS_REFERENCED(curFrame) ? 'B' : 'b';

    const bool writeCutree = m_param->rc.cuTree && IS_REFERENCED(curFrame) && !m_param->rc.bStatRead;
    if (!m_statFileOut || (writeCutree && !m_cutreeStatFileOut))
        goto writeFailure;
    
    if (!curEncData.m_param->bMultiPassOptRPS)
    {
        if (fprintf(m_statFileOut,
            "in:%d out:%d type:%c q:%.2f q-aq:%.2f q-noVbv:%.2f q-Rceq:%.2f tex:%d mv:%d misc:%d icu:%.2f pcu:%.2f scu:%.2f sc:%d ;\n",
            rce->poc, rce->encodeOrder,
            cType, curEncData.m_avgQpRc, curEncData.m_avgQpAq,
            rce->qpNoVbv, rce->qRceq,
            curFrame->m_encData->m_frameStats.coeffBits,
            curFrame->m_encData->m_frameStats.mvBits,
            curFrame->m_encData->m_frameStats.miscBits,
            curFrame->m_encData->m_frameStats.percent8x8Intra * m_ncu,
            curFrame->m_encData->m_frameStats.percent8x8Inter * m_ncu,
            curFrame->m_encData->m_frameStats.percent8x8Skip  * m_ncu,
            curFrame->m_lowres.bScenecut) < 0)
            goto writeFailure;
    }
    else
    {
        RPS* rpsWriter = &curFrame->m_encData->m_slice->m_rps;
        int i, num = rpsWriter->numberOfPictures;
        char deltaPOC[128] = {};
        char bUsed[40] = {};
        std::snprintf(deltaPOC, sizeof(deltaPOC), "deltapoc:~");
        std::snprintf(bUsed, sizeof(bUsed), "bused:~");

        for (i = 0; i < num; i++)
        {
            std::snprintf(deltaPOC + std::strlen(deltaPOC), sizeof(deltaPOC) - std::strlen(deltaPOC), "%d~", rpsWriter->deltaPOC[i]);
            std::snprintf(bUsed + std::strlen(bUsed), sizeof(bUsed) - std::strlen(bUsed), "%d~", rpsWriter->bUsed[i]);
        }

        if (fprintf(m_statFileOut,
            "in:%d out:%d type:%c q:%.2f q-aq:%.2f q-noVbv:%.2f q-Rceq:%.2f tex:%d mv:%d misc:%d icu:%.2f pcu:%.2f scu:%.2f nump:%d numnegp:%d numposp:%d %s %s ;\n",
            rce->poc, rce->encodeOrder,
            cType, curEncData.m_avgQpRc, curEncData.m_avgQpAq,
            rce->qpNoVbv, rce->qRceq,
            curFrame->m_encData->m_frameStats.coeffBits,
            curFrame->m_encData->m_frameStats.mvBits,
            curFrame->m_encData->m_frameStats.miscBits,
            curFrame->m_encData->m_frameStats.percent8x8Intra * m_ncu,
            curFrame->m_encData->m_frameStats.percent8x8Inter * m_ncu,
            curFrame->m_encData->m_frameStats.percent8x8Skip  * m_ncu,
            rpsWriter->numberOfPictures,
            rpsWriter->numberOfNegativePictures,
            rpsWriter->numberOfPositivePictures,
            deltaPOC, bUsed) < 0)
            goto writeFailure;
    }
    /* Don't re-write the data in multi-pass mode. */
    if (writeCutree)
    {
        uint8_t sliceType = (uint8_t)rce->sliceType;
        primitives.fix8Pack(m_cuTreeStats.qpBuffer[0], curFrame->m_lowres.qpCuTreeOffset, ncu);

        if (fwrite(&sliceType, 1, 1, m_cutreeStatFileOut) < 1)
            goto writeFailure;
        if (fwrite(m_cuTreeStats.qpBuffer[0], sizeof(uint16_t), ncu, m_cutreeStatFileOut) < (size_t)ncu)
            goto writeFailure;
    }
    ++m_statsFramesWritten;
    return 0;

    writeFailure:
    m_statsWriteFailed = true;
    x265_log(m_param, X265_LOG_ERROR, "RatecontrolEnd: stats file write failure\n");
    failStatsWrite(m_statFileOut, "output stats file");
    failStatsWrite(m_cutreeStatFileOut, "cutree output stats file");
    return 1;
}
#if defined(_MSC_VER)
#pragma warning(disable: 4996) // POSIX function names are just fine, thank you
#endif

/* called when the encoder is flushing, and thus the final frame count is
 * unambiguously known */
void RateControl::setFinalFrameCount(int count)
{
    m_finalFrameCount.set(count);
    /* unblock waiting threads */
    m_startEndOrder.poke();
}

/* called when the encoder is closing, and no more frames will be output.
 * all blocked functions must finish so the frame encoder threads can be
 * closed */
void RateControl::terminate()
{
    m_bTerminated.store(true);
    /* unblock waiting threads */
    m_startEndOrder.poke();
}

bool RateControl::closeStats(bool encodeComplete) noexcept
{
    if (m_statsClosed)
        return m_statsFinishedOk;
    m_statsClosed = true;
    if (m_statsPath.empty())
        return true;

    const char* fileName = *m_baseParam->rc.statFileName ? m_baseParam->rc.statFileName : s_defaultStatFileName;
    auto closeOutput = [&](FILE*& file, const char* suffix)
    {
        if (!file)
            return true;
        bool closeFailed = ferror(file) != 0;
        if (fclose(file))
            closeFailed = true;
        file = nullptr;
        if (closeFailed)
            x265_log_file(m_baseParam, X265_LOG_ERROR, "failed to close temporary stats file for \"%s%s\"\n", fileName, suffix);
        return !closeFailed;
    };
    const bool paired = m_baseParam->rc.cuTree && !m_baseParam->rc.bStatRead;
    const bool streamsReady = m_statFileOut && (!paired || m_cutreeStatFileOut);
    const bool statsClosed = closeOutput(m_statFileOut, "");
    const bool cutreeClosed = closeOutput(m_cutreeStatFileOut, ".cutree");
    m_statsFinishedOk = statsClosed && cutreeClosed && !m_statsWriteFailed;
    if (encodeComplete && m_statsFinishedOk &&
        (!streamsReady || m_statsFramesWritten <= 0 || m_statsFramesWritten != m_top->m_encodedFrameNum))
    {
        x265_log_file(m_baseParam, X265_LOG_ERROR, "incomplete stats output for \"%s\"\n", fileName);
        m_statsFinishedOk = false;
    }
    return m_statsFinishedOk;
}

bool RateControl::moveStats(const char* statsDestination, const char* cutreeDestination) noexcept
{
    if (m_statsFinished || !statsDestination || !*statsDestination || !m_statTempOwned ||
        (m_cutreeTempOwned && (!cutreeDestination || !*cutreeDestination)) || !closeStats(true))
        return false;

    auto move = [&](const fs::path& source, const fs::path& target, const char* destination, bool& owned)
    {
        std::error_code error;
        fs::rename(source, target, error);
        if (error)
        {
            x265_log_file(m_baseParam, X265_LOG_ERROR, "failed to stage stats file \"%s\" (error %d)\n",
                          destination, error.value());
            return false;
        }
        owned = false;
        return true;
    };

    try
    {
        std::error_code error;
        const fs::path statsTarget = statsIoPath(statsAbsolutePath(statsDestination, error));
        fs::path cutreeTarget;
        if (!error && m_cutreeTempOwned)
            cutreeTarget = statsIoPath(statsAbsolutePath(cutreeDestination, error));
        if (error)
            x265_log_file(m_baseParam, X265_LOG_ERROR, "failed to resolve staged stats destinations (error %d)\n", error.value());
        else if (move(m_statsTempPath, statsTarget, statsDestination, m_statTempOwned) &&
                 (!m_cutreeTempOwned || move(m_cutreeTempPath, cutreeTarget, cutreeDestination, m_cutreeTempOwned)))
            return finishStats(false);
    }
    catch (...)
    {
        x265_log_file(m_baseParam, X265_LOG_ERROR, "%s", "failed to prepare staged stats destinations\n");
    }
    m_statsFinishedOk = false;
    return false;
}

bool RateControl::finishStats(bool encodeComplete) noexcept
{
    if (m_statsFinished)
        return m_statsFinishedOk;
    m_statsFinished = true;
    if (m_statsPath.empty())
        return true;
    // shortcut: direct API callers serialize writers to the same stats path; reuse directory locks if concurrent writers are needed.
    const bool publish = closeStats(encodeComplete) && encodeComplete;

    const char* fileName = *m_baseParam->rc.statFileName ? m_baseParam->rc.statFileName : s_defaultStatFileName;
    fs::path backupDirectory;
    fs::path backup;
    auto logError = [&](const char* action, const std::error_code& error)
    {
        x265_log_file(m_baseParam, X265_LOG_ERROR, "%s for \"%s\" (error %d)\n", action, fileName, error.value());
    };
    auto removeOwned = [&](const fs::path& path)
    {
        std::error_code error;
        fs::remove(path, error);
        if (error)
            logError("failed to remove stats transaction file", error);
    };

    bool keepBackup = false;
    if (publish)
    {
        try
        {
            const fs::path stats = statsIoPath(m_statsPath);
            fs::path cutree;
            std::string backupName;
            std::error_code error;
            bool cutreePublished = false;
            if (m_cutreeTempOwned)
            {
                cutree = m_statsPath;
                cutree += ".cutree";
                cutree = statsIoPath(cutree);
                const auto oldCutree = fs::symlink_status(cutree, error);
                if (oldCutree.type() == fs::file_type::not_found)
                    error.clear();
                else if (!error && fs::is_regular_file(oldCutree))
                {
                    backupDirectory = makeStatsDirectory(m_statsPath.parent_path(), ".x265-stats-backup-", error);
                    if (!backupDirectory.empty())
                    {
                        backup = statsIoPath(backupDirectory / "cutree");
                        backupName = backup.u8string();
                        fs::create_hard_link(cutree, backup, error);
                        if (error)
                            fs::copy_file(cutree, backup, error);
                    }
                }
                else if (!error)
                    error = std::make_error_code(std::errc::invalid_argument);

                // After replacing the sidecar, the text publish and rollback use only prepared paths.
                if (!error)
                {
                    fs::rename(m_cutreeTempPath, cutree, error);
                    cutreePublished = !error;
                    if (cutreePublished)
                        m_cutreeTempOwned = false;
                }
                if (error)
                    logError("failed to publish CU-tree stats", error);
            }
            if (!error)
            {
                fs::rename(m_statsTempPath, stats, error);
                if (error)
                    logError("failed to publish stats", error);
                else
                    m_statTempOwned = false;
            }
            if (error && cutreePublished)
            {
                std::error_code rollbackError;
                if (!backup.empty())
                    fs::rename(backup, cutree, rollbackError);
                else
                    fs::remove(cutree, rollbackError);
                if (rollbackError)
                {
                    logError("failed to roll back CU-tree stats", rollbackError);
                    keepBackup = !backup.empty();
                    if (keepBackup)
                        x265_log_file(m_baseParam, X265_LOG_ERROR, "previous CU-tree stats retained at \"%s\"\n",
                                      backupName.c_str());
                }
            }
            m_statsFinishedOk = !error;
        }
        catch (...)
        {
            m_statsFinishedOk = false;
            x265_log_file(m_baseParam, X265_LOG_ERROR, "failed to prepare publication of stats for \"%s\"\n", fileName);
        }
    }
    if (!backupDirectory.empty() && !keepBackup)
    {
        if (!backup.empty())
            removeOwned(backup);
        removeOwned(backupDirectory);
    }
    if (m_cutreeTempOwned)
        removeOwned(m_cutreeTempPath);
    if (m_statTempOwned)
        removeOwned(m_statsTempPath);
    if (!m_statsTempDirectory.empty())
        removeOwned(m_statsTempDirectory);
    return m_statsFinishedOk;
}

void RateControl::destroy()
{
    finishStats(false);
    unmapCutreeStats();
    const char *fileName = m_param->rc.statFileName;
    if (!std::strlen(fileName))
        fileName = s_defaultStatFileName;

    if (m_cutreeStatFileIn)
    {
        char *cutreeFileName = x265_strcatFilename(fileName, ".cutree");
        bool closeFailed = ferror(m_cutreeStatFileIn) != 0;
        if (fclose(m_cutreeStatFileIn))
            closeFailed = true;
        if (closeFailed)
            x265_log_file(m_param, X265_LOG_WARNING, "failed to close cutree input stats file \"%s\"\n", cutreeFileName ? cutreeFileName : fileName);
        X265_FREE(cutreeFileName);
    }

    delete[] m_rce2Pass;
    X265_FREE(m_encOrder);
    for (int i = 0; i < 2; i++)
        X265_FREE(m_cuTreeStats.qpBuffer[i]);
    
    if (m_relativeComplexity)
        X265_FREE(m_relativeComplexity);

}

bool RateControl::splitdeltaPOC(const char deltapoc[], RateControlEntry *rce)
{
    if (!deltapoc || !rce)
        return false;

    int idx = 0, length = 0;
    char tmpStr[128] = {};
    const char* src = deltapoc;
    const char* buf = std::strstr(src, "~");
    while (buf)
    {
        length = (int)(buf - src);
        if (length != 0)
        {
            if (idx >= rce->rpsData.numberOfPictures)
            {
                x265_log(m_param, X265_LOG_ERROR, "RPS deltaPOC entries exceed expected picture count\n");
                return false;
            }
            if (length >= (int)sizeof(tmpStr))
            {
                x265_log(m_param, X265_LOG_ERROR, "RPS deltaPOC entry exceeds supported length\n");
                return false;
            }
            std::memcpy(tmpStr, src, length);
            tmpStr[length] = '\0';
            int deltaPOC = 0;
            if (!parseRateControlIntToken(tmpStr, deltaPOC))
            {
                x265_log(m_param, X265_LOG_ERROR, "Invalid RPS deltaPOC entry\n");
                return false;
            }
            rce->rpsData.deltaPOC[idx] = deltaPOC;
            idx++;
        }
        src += (length + 1);
        buf = std::strstr(src, "~");
    }

    if (idx != rce->rpsData.numberOfPictures)
    {
        x265_log(m_param, X265_LOG_ERROR, "RPS deltaPOC entries do not match expected picture count\n");
        return false;
    }

    return true;
}

bool RateControl::splitbUsed(const char bused[], RateControlEntry *rce)
{
    if (!bused || !rce)
        return false;

    int idx = 0, length = 0;
    char tmpStr[128] = {};
    const char* src = bused;
    const char* buf = std::strstr(src, "~");
    while (buf)
    {
        length = (int)(buf - src);
        if (length != 0)
        {
            if (idx >= rce->rpsData.numberOfPictures)
            {
                x265_log(m_param, X265_LOG_ERROR, "RPS bused entries exceed expected picture count\n");
                return false;
            }
            if (length >= (int)sizeof(tmpStr))
            {
                x265_log(m_param, X265_LOG_ERROR, "RPS bused entry exceeds supported length\n");
                return false;
            }
            std::memcpy(tmpStr, src, length);
            tmpStr[length] = '\0';
            int bUsed = 0;
            if (!parseRateControlIntToken(tmpStr, bUsed) || bUsed < 0 || bUsed > 1)
            {
                x265_log(m_param, X265_LOG_ERROR, "Invalid RPS bused entry\n");
                return false;
            }
            rce->rpsData.bUsed[idx] = bUsed > 0;
            idx++;
        }
        src += (length + 1);
        buf = std::strstr(src, "~");
    }

    if (idx != rce->rpsData.numberOfPictures)
    {
        x265_log(m_param, X265_LOG_ERROR, "RPS bused entries do not match expected picture count\n");
        return false;
    }

    return true;
}

double RateControl::forwardMasking(Frame* curFrame, double q)
{
    int lastScenecut = curFrame->m_forwardScenecut;
    if (lastScenecut < 0)
        return q;

    double qp = x265_qScale2qp(q);
    uint32_t maxWindowSize = uint32_t((m_param->fwdMaxScenecutWindow / 1000.0) * m_fps + 0.5);
    uint32_t windowSize[6], accumulatedMs = 0;

    double fwdRefQpDelta[6], fwdNonRefQpDelta[6], sliceTypeDelta[6];
    for (int i = 0; i < 6; i++)
    {
        accumulatedMs += m_param->fwdScenecutWindow[i];
        windowSize[i] = uint32_t((accumulatedMs / 1000.0) * m_fps + 0.5);
        fwdRefQpDelta[i] = double(m_param->fwdRefQpDelta[i]);
        fwdNonRefQpDelta[i] = double(m_param->fwdNonRefQpDelta[i]);
        sliceTypeDelta[i] = SLICE_TYPE_DELTA * fwdRefQpDelta[i];
    }


    //Check whether the current frame is within the forward window
    if (curFrame->m_poc > lastScenecut && curFrame->m_poc <= (lastScenecut + int(maxWindowSize)))
        curFrame->m_isInsideWindow = FORWARD_WINDOW;
    if (curFrame->m_isInsideWindow == FORWARD_WINDOW)
    {
        if (IS_X265_TYPE_I(curFrame->m_lowres.sliceType) || curFrame->m_lowres.bScenecut)
        {
            m_top->m_rateControl->m_lastScenecutAwareIFrame = curFrame->m_poc;
        }
        else if (curFrame->m_lowres.sliceType == X265_TYPE_P)
        {
            //Add offsets corresponding to the window in which the P-frame occurs
            if (curFrame->m_poc <= (lastScenecut + int(windowSize[0])))
                qp += fwdRefQpDelta[0] - sliceTypeDelta[0];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[0]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[1]))))
                qp += fwdRefQpDelta[1] - sliceTypeDelta[1];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[1]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[2]))))
                qp += fwdRefQpDelta[2] - sliceTypeDelta[2];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[2]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[3]))))
                qp += fwdRefQpDelta[3] - sliceTypeDelta[3];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[3]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[4]))))
                qp += fwdRefQpDelta[4] - sliceTypeDelta[4];
            else if (curFrame->m_poc > lastScenecut + int(windowSize[4]))
                qp += fwdRefQpDelta[5] - sliceTypeDelta[5];
        }
        else if (curFrame->m_lowres.sliceType == X265_TYPE_BREF)
        {
            //Add offsets corresponding to the window in which the B-frame occurs
            if (curFrame->m_poc <= (lastScenecut + int(windowSize[0])))
                qp += fwdRefQpDelta[0];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[0]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[1]))))
                qp += fwdRefQpDelta[1];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[1]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[2]))))
                qp += fwdRefQpDelta[2];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[2]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[3]))))
                qp += fwdRefQpDelta[3];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[3]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[4]))))
                qp += fwdRefQpDelta[4];
            else if (curFrame->m_poc > lastScenecut + int(windowSize[4]))
                qp += fwdRefQpDelta[5];
        }
        else if (curFrame->m_lowres.sliceType == X265_TYPE_B)
        {
            //Add offsets corresponding to the window in which the b-frame occurs
            if (curFrame->m_poc <= (lastScenecut + int(windowSize[0])))
                qp += fwdNonRefQpDelta[0];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[0]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[1]))))
                qp += fwdNonRefQpDelta[1];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[1]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[2]))))
                qp += fwdNonRefQpDelta[2];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[2]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[3]))))
                qp += fwdNonRefQpDelta[3];
            else if (((curFrame->m_poc) > (lastScenecut + int(windowSize[3]))) && ((curFrame->m_poc) <= (lastScenecut + int(windowSize[4]))))
                qp += fwdNonRefQpDelta[4];
            else if (curFrame->m_poc > lastScenecut + int(windowSize[4]))
                qp += fwdNonRefQpDelta[5];
        }
    }

    return x265_qp2qScale(qp);
}
double RateControl::backwardMasking(Frame* curFrame, double q)
{
    int lastScenecut = curFrame->m_backwardScenecut;
    if (lastScenecut <= curFrame->m_poc)
        return q;

    double qp = x265_qScale2qp(q);
    uint32_t windowSize[6], accumulatedMs = 0;

    double bwdRefQpDelta[6], bwdNonRefQpDelta[6], sliceTypeDelta[6];
    for (int i = 0; i < 6; i++)
    {
        accumulatedMs += m_param->bwdScenecutWindow[i];
        windowSize[i] = uint32_t((accumulatedMs / 1000.0) * m_fps + 0.5);
        bwdRefQpDelta[i] = double(m_param->bwdRefQpDelta[i]);
        bwdNonRefQpDelta[i] = double(m_param->bwdNonRefQpDelta[i]);

        if (bwdRefQpDelta[i] < 0)
            bwdRefQpDelta[i] = BWD_WINDOW_DELTA * m_param->fwdRefQpDelta[i];
        sliceTypeDelta[i] = SLICE_TYPE_DELTA * bwdRefQpDelta[i];

        if (bwdNonRefQpDelta[i] < 0)
            bwdNonRefQpDelta[i] = bwdRefQpDelta[i] + sliceTypeDelta[i];
    }

    if (curFrame->m_isInsideWindow == BACKWARD_WINDOW)
    {
        if (curFrame->m_lowres.sliceType == X265_TYPE_P)
        {
            //Add offsets corresponding to the window in which the P-frame occurs
            if (curFrame->m_poc >= (lastScenecut - int(windowSize[0])))
                qp += bwdRefQpDelta[0] - sliceTypeDelta[0];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[0]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[1]))))
                qp += bwdRefQpDelta[1] - sliceTypeDelta[1];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[1]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[2]))))
                qp += bwdRefQpDelta[2] - sliceTypeDelta[2];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[2]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[3]))))
                qp += bwdRefQpDelta[3] - sliceTypeDelta[3];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[3]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[4]))))
                qp += bwdRefQpDelta[4] - sliceTypeDelta[4];
            else if (curFrame->m_poc < lastScenecut - int(windowSize[4]))
                qp += bwdRefQpDelta[5] - sliceTypeDelta[5];
        }
        else if (curFrame->m_lowres.sliceType == X265_TYPE_BREF)
        {
            //Add offsets corresponding to the window in which the B-frame occurs
            if (curFrame->m_poc >= (lastScenecut - int(windowSize[0])))
                qp += bwdRefQpDelta[0];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[0]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[1]))))
                qp += bwdRefQpDelta[1];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[1]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[2]))))
                qp += bwdRefQpDelta[2];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[2]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[3]))))
                qp += bwdRefQpDelta[3];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[3]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[4]))))
                qp += bwdRefQpDelta[4];
            else if (curFrame->m_poc < lastScenecut - int(windowSize[4]))
                qp += bwdRefQpDelta[5];
        }
        else if (curFrame->m_lowres.sliceType == X265_TYPE_B)
        {
            //Add offsets corresponding to the window in which the b-frame occurs
            if (curFrame->m_poc >= (lastScenecut - int(windowSize[0])))
                qp += bwdNonRefQpDelta[0];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[0]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[1]))))
                qp += bwdNonRefQpDelta[1];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[1]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[2]))))
                qp += bwdNonRefQpDelta[2];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[2]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[3]))))
                qp += bwdNonRefQpDelta[3];
            else if (((curFrame->m_poc) < (lastScenecut - int(windowSize[3]))) && ((curFrame->m_poc) >= (lastScenecut - int(windowSize[4]))))
                qp += bwdNonRefQpDelta[4];
            else if (curFrame->m_poc < lastScenecut - int(windowSize[4]))
                qp += bwdNonRefQpDelta[5];
        }
    }

    return x265_qp2qScale(qp);
}
