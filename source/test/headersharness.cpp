/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "x265.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#if !EXPORT_C_API
namespace X265_NS {
const x265_api* x265_api_get(int bitDepth);
}
#endif

static bool checkHeaderSei(const x265_nal& nal, uint32_t prefixSize, bool info, bool cll)
{
    const uint8_t cllPayload[] = { CONTENT_LIGHT_LEVEL_INFO, 4, 0x03, 0xe8, 0x00, 0xc8 };
    if (nal.sizeBytes <= prefixSize + 2 || nal.payload[nal.sizeBytes - 1] != 0x80)
        return false;

    const uint8_t* p = nal.payload + prefixSize + 2;
    const uint8_t* end = nal.payload + nal.sizeBytes - 1;
    if (cll)
    {
        if (static_cast<size_t>(end - p) < sizeof(cllPayload) || std::memcmp(p, cllPayload, sizeof(cllPayload)))
            return false;
        p += sizeof(cllPayload);
    }
    if (!info)
        return p == end;
    if (p == end || *p++ != USER_DATA_UNREGISTERED)
        return false;

    size_t size = 0;
    while (p < end && *p == 0xff)
        size += *p++;
    if (p == end)
        return false;
    size += *p++;

    const char infoPrefix[] = "x265 ";
    return size == static_cast<size_t>(end - p) && size >= 16 + sizeof(infoPrefix) - 1 &&
           std::memcmp(p + 16, infoPrefix, sizeof(infoPrefix) - 1) == 0;
}

static bool checkEncoderHeaders(const x265_api& api, bool annexB, bool single, bool info, bool cll)
{
    x265_param param;
    if (api.param_default_preset(&param, "ultrafast", "zerolatency") < 0)
        return false;
    param.sourceWidth = param.sourceHeight = 64;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.frameNumThreads = 1;
    std::memcpy(param.numaPools, "none", sizeof("none"));
    param.logLevel = X265_LOG_NONE;
    param.bAnnexB = annexB;
    param.bRepeatHeaders = 0;
    param.bSingleSeiNal = single;
    param.bEmitInfoSEI = info;
    // Keep single-SEI mode active even when there is no header SEI payload.
    param.bEmitHDR10SEI = cll || !info;
    param.bEmitCLL = cll;
    if (cll)
    {
        param.maxCLL = 1000;
        param.maxFALL = 200;
    }

    std::unique_ptr<x265_encoder, decltype(api.encoder_close)> encoder(api.encoder_open(&param), api.encoder_close);
    if (!encoder)
        return false;

    x265_nal* nal = nullptr;
    uint32_t count = 0;
    const int headerBytes = api.encoder_headers(encoder.get(), &nal, &count);
    const std::array<uint32_t, 4> types = { NAL_UNIT_VPS, NAL_UNIT_SPS, NAL_UNIT_PPS, NAL_UNIT_PREFIX_SEI };
    const size_t expectedCount = info || cll ? 4 : 3;
    if (headerBytes <= 0 || !nal || count != expectedCount)
    {
        std::fprintf(stderr, "encoder_headers returned %u NAL units, expected %zu\n", count, expectedCount);
        return false;
    }

    std::array<uint32_t, types.size()> sizes = {};
    size_t offset = 0;
    for (size_t i = 0; i < expectedCount; i++)
    {
        const uint32_t prefixSize = annexB && types[i] == NAL_UNIT_PREFIX_SEI ? 3 : 4;
        sizes[i] = nal[i].sizeBytes;
        if (nal[i].type != types[i] || nal[i].payload != nal[0].payload + offset || sizes[i] < 6 ||
            offset + sizes[i] > static_cast<size_t>(headerBytes))
            return false;
        if (annexB)
        {
            if (std::memcmp(nal[i].payload, prefixSize == 3 ? "\0\0\1" : "\0\0\0\1", prefixSize))
                return false;
        }
        else
        {
            const uint8_t* p = nal[i].payload;
            uint32_t payloadSize = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
            if (payloadSize != sizes[i] - 4)
                return false;
        }
        if (types[i] == NAL_UNIT_PREFIX_SEI && !checkHeaderSei(nal[i], prefixSize, info, cll))
            return false;
        offset += sizes[i];
    }
    if (offset != static_cast<size_t>(headerBytes))
        return false;

    const std::vector<uint8_t> expected(nal[0].payload, nal[0].payload + headerBytes);
    const auto headersMatch = [&](uint32_t* countOut) {
        const int bytes = api.encoder_headers(encoder.get(), &nal, countOut);
        if (countOut && *countOut != expectedCount)
        {
            std::fprintf(stderr, "encoder_headers returned %u NAL units, expected %zu\n", *countOut, expectedCount);
            return false;
        }
        if (bytes != headerBytes || !nal)
            return false;
        size_t pos = 0;
        for (size_t i = 0; i < expectedCount; i++)
        {
            if (nal[i].type != types[i] || nal[i].sizeBytes != sizes[i] || nal[i].payload != nal[0].payload + pos)
                return false;
            pos += sizes[i];
        }
        return std::memcmp(nal[0].payload, expected.data(), expected.size()) == 0;
    };
    if (!headersMatch(&count) || !headersMatch(&count) || !headersMatch(nullptr))
        return false;

    uint8_t y[64 * 64] = {};
    uint8_t chroma[32 * 32] = {};
    x265_picture pic;
    api.picture_init(&param, &pic);
    pic.bitDepth = 8;
    pic.planes[0] = y;
    pic.planes[1] = pic.planes[2] = chroma;
    pic.stride[0] = 64;
    pic.stride[1] = pic.stride[2] = 32;
    int encoded = api.encoder_encode(encoder.get(), &nal, &count, &pic, nullptr);
    if (encoded == 0)
        encoded = api.encoder_encode(encoder.get(), &nal, &count, nullptr, nullptr);
    if (encoded != 1 || !nal || !count || nal[count - 1].type >= NAL_UNIT_VPS || !headersMatch(&count))
        return false;

    return api.encoder_encode(encoder.get(), &nal, &count, nullptr, nullptr) == 0;
}

bool testEncoderHeaders()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;
    const struct {
        bool single, info, cll;
    } cases[] = {
        { false, true,  false },
        { true,  true,  false },
        { true,  false, true },
        { true,  true,  true },
        { true,  false, false },
    };
    bool ok = true;
    for (bool annexB : { true, false })
    {
        for (const auto& test : cases)
        {
            if (!checkEncoderHeaders(*api, annexB, test.single, test.info, test.cll))
            {
                std::fprintf(stderr, "Encoder headers failed for %s output (single=%d, info=%d, CLL=%d)\n",
                             annexB ? "Annex B" : "length-prefixed", test.single, test.info, test.cll);
                ok = false;
            }
        }
    }
    return ok;
}
