/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "x265.h"

#include <cstdio>
#include <cstring>
#include <memory>

#if !EXPORT_C_API
namespace X265_NS {
const x265_api* x265_api_get(int bitDepth);
}
#endif

static constexpr uint8_t preferredTransfer = 18;

static bool checkPrefixSei(const x265_nal* nals, uint32_t count, int poc,
                           bool withHeaderSei, bool withUserSei, bool withTransferSei)
{
    const uint8_t cll[] = { CONTENT_LIGHT_LEVEL_INFO, 4, 0x03, 0xe8, 0x00, 0xc8 };
    const uint8_t transfer[] = { ALTERNATIVE_TRANSFER_CHARACTERISTICS, 1, preferredTransfer };
    const uint8_t marker[] = { 0x54, 0x53, 0x45, static_cast<uint8_t>(poc + 1) };
    const uint32_t transferOffset = 6 + (withHeaderSei ? sizeof(cll) : 0); // NAL length and header, then optional CLL
    const uint32_t userOffset = transferOffset + (withTransferSei ? sizeof(transfer) : 0);
    const uint32_t userSize = 16 + sizeof(marker); // UUID followed by fixture bytes, with no emulation prevention
    const uint32_t expectedBytes = userOffset + (withUserSei ? 2 + userSize : 0) + 1;
    const unsigned expectedCount = withHeaderSei || withUserSei || withTransferSei;
    unsigned prefixCount = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        const x265_nal& nal = nals[i];
        if (nal.type != NAL_UNIT_PREFIX_SEI)
            continue;
        if (++prefixCount > expectedCount || !nal.payload || nal.sizeBytes != expectedBytes ||
            (withHeaderSei && std::memcmp(nal.payload + 6, cll, sizeof(cll))) ||
            (withTransferSei && std::memcmp(nal.payload + transferOffset, transfer, sizeof(transfer))) ||
            nal.payload[nal.sizeBytes - 1] != 0x80)
            return false;
        if (withUserSei && (nal.payload[userOffset] != USER_DATA_UNREGISTERED || nal.payload[userOffset + 1] != userSize ||
            std::memcmp(nal.payload + userOffset + 2 + 16, marker, sizeof(marker))))
            return false;
    }
    return prefixCount == expectedCount;
}

static bool checkEncoderSei(const x265_api& api, bool single, bool aud, bool repeat, bool user = true, bool transfer = false)
{
    constexpr int frames = 4;
    x265_param param;
    if (api.param_default_preset(&param, "ultrafast", "zerolatency") < 0)
        return false;
    param.sourceWidth = param.sourceHeight = 64;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.frameNumThreads = 1;
    param.keyframeMax = 2;
    param.keyframeMin = 1;
    param.bOpenGOP = 0;
    std::memcpy(param.numaPools, "none", sizeof("none"));
    param.logLevel = X265_LOG_NONE;
    param.bAnnexB = 0;
    param.bSingleSeiNal = single;
    param.bEnableAccessUnitDelimiters = aud;
    param.bRepeatHeaders = repeat;
    // Keep single SEI enabled before any per-picture payload is supplied.
    param.bEmitInfoSEI = !repeat && user;
    if (transfer)
        param.preferredTransferCharacteristics = preferredTransfer;
    if (repeat && user)
    {
        param.maxCLL = 1000;
        param.maxFALL = 200;
    }

    std::unique_ptr<x265_encoder, decltype(api.encoder_close)> encoder(api.encoder_open(&param), api.encoder_close);
    if (!encoder)
        return false;

    uint8_t y[64 * 64] = {};
    uint8_t chroma[32 * 32] = {};
    x265_picture pic, out = {};
    api.picture_init(&param, &pic);
    pic.bitDepth = 8;
    pic.planes[0] = y;
    pic.planes[1] = pic.planes[2] = chroma;
    pic.stride[0] = 64;
    pic.stride[1] = pic.stride[2] = 32;

    int observed = 0;
    for (int i = 0; i <= 2 * frames; i++)
    {
        uint8_t marker[] = { 0x54, 0x53, 0x45, static_cast<uint8_t>(i + 1) };
        x265_sei_payload payload = { sizeof(marker), USER_DATA_UNREGISTERED, marker };
        if (user)
            pic.userSEI = { 1, &payload };
        pic.pts = i;
        pic.sliceType = (i % 2) ? X265_TYPE_P : X265_TYPE_IDR;

        x265_nal* nals = nullptr;
        uint32_t count = 0;
        const int encoded = api.encoder_encode(encoder.get(), &nals, &count, i < frames ? &pic : nullptr, &out);
        if (encoded == 0 && i >= frames)
            return observed == frames;
        const bool keyframe = !(out.poc % 2);
        if (encoded < 0 || (encoded && (!nals || out.poc != observed ||
            !checkPrefixSei(nals, count, out.poc, repeat && user && keyframe, user, transfer && keyframe))))
        {
            std::fprintf(stderr, "Invalid prefix SEI for frame %d (single=%d, AUD=%d, repeat=%d, user=%d, transfer=%d)\n",
                         observed, single, aud, repeat, user, transfer);
            return false;
        }
        observed += encoded;
    }
    return false;
}

bool testEncoderSei()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;
    bool ok = checkEncoderSei(*api, true, false, false) && checkEncoderSei(*api, true, true, false) &&
              checkEncoderSei(*api, true, false, true) && checkEncoderSei(*api, false, false, false);
    ok = checkEncoderSei(*api, true, false, true, false) && ok;
    return checkEncoderSei(*api, true, false, false, false, true) && ok;
}
