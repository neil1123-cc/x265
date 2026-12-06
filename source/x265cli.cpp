/*****************************************************************************
 * Copyright (C) 2013-2020 MulticoreWare, Inc
 *
 * Authors: Steve Borho <steve@borho.org>
 *          Min Chen <chenm003@163.com>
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

#include "x265cli.h"
#include "abrEncApp.h"
#include "svt.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>

#define START_CODE 0x00000001
#define START_CODE_BYTES 4

#ifdef __cplusplus
namespace X265_NS {
#endif

    static const int CONFIG_LINE_BUFFER_SIZE = 4096;

    static bool copyCLIString(char* dst, size_t dstSize, const char* src, const char* context)
    {
        if (!dst || !dstSize || !src)
            return false;

        size_t length = std::strlen(src);
        if (length >= dstSize)
        {
            x265_log(nullptr, X265_LOG_ERROR, "%s exceeds supported length\n", context);
            return false;
        }

        std::memcpy(dst, src, length + 1);
        return true;
    }

#if _WIN32
    static bool ordinaryStatsComponent(const std::wstring& name)
    {
        if (name.empty() || name.back() == L'.' || name.back() == L' ' ||
            name.find_first_of(L":<>\"|?*") != std::wstring::npos ||
            std::any_of(name.begin(), name.end(), [](wchar_t ch) { return ch < L' '; }))
            return false;

        auto stem = name.substr(0, name.find(L'.'));
        while (!stem.empty() && stem.back() == L' ')
            stem.pop_back();
        for (auto& ch : stem)
            if (ch >= L'a' && ch <= L'z')
                ch -= L'a' - L'A';
        if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
            stem == L"CONIN$" || stem == L"CONOUT$" || stem == L"CLOCK$")
            return false;
        return stem.size() != 4 || (!stem.starts_with(L"COM") && !stem.starts_with(L"LPT")) ||
            std::wcschr(L"0123456789\u00B9\u00B2\u00B3", stem.back()) == nullptr;
    }

    static std::u8string relativeStatsPath(const char* filename)
    {
        namespace fs = std::filesystem;
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, nullptr, 0))
            return {};
        fs::path path = std::u8string(filename, filename + std::strlen(filename));
        const auto name = path.native();
        if (name.starts_with(LR"(\\?\UNC\)"))
            path = LR"(\\)" + name.substr(8);
        else if (name.starts_with(LR"(\\?\)"))
        {
            if (name.size() < 7 || name[5] != L':' || name[6] != L'\\')
                return {};
            path = name.substr(4);
        }
        else if (name.starts_with(LR"(\\.\)"))
            return {};
        path.make_preferred();
        if (!path.is_absolute() || path != path.lexically_normal())
            return {};
        for (const auto& component : path.relative_path())
            if (!ordinaryStatsComponent(component.native()))
                return {};

        std::error_code error;
        const auto cwd = fs::current_path(error);
        if (error)
            return {};
        const auto relative = path.lexically_relative(cwd);
        if (relative.empty())
            return {};
        // Avoid silently changing the destination when it has special Windows path syntax.
        const auto resolved = fs::absolute(relative, error);
        if (error || resolved != path)
            return {};
        return relative.u8string();
    }
#endif

    static bool tokenizeConfigFileArgs(char* start, char** args, int maxArgs, int& argCount, const char* context)
    {
        if (!start || !args || maxArgs < 2)
        {
            x265_log(nullptr, X265_LOG_ERROR, "%s is missing arguments\n", context);
            return false;
        }

        return walkConfigTokens(start,
            [&]() -> bool
            {
                x265_log(nullptr, X265_LOG_ERROR, "%s is missing arguments\n", context);
                return false;
            },
            [&](char* token) -> bool
            {
                if (argCount + 1 >= maxArgs)
                {
                    x265_log(nullptr, X265_LOG_ERROR, "%s exceeds supported argument count\n", context);
                    return false;
                }
                args[argCount] = token;
                return true;
            },
            [&](char* token, char ch, size_t tokenLength) -> bool
            {
                token[tokenLength] = ch;
                return true;
            },
            [&](char* token, size_t tokenLength) -> bool
            {
                token[tokenLength] = '\0';
                argCount++;
                return true;
            },
            [&]() -> bool
            {
                x265_log(nullptr, X265_LOG_ERROR, "%s has an unterminated quoted argument\n", context);
                return false;
            },
            [&]() -> bool
            {
                x265_log(nullptr, X265_LOG_ERROR, "%s has an empty argument\n", context);
                return false;
            }) && (args[argCount] = nullptr, true);
    }

    static bool prepareConfigSubparseArgs(char* start, char** args, int maxArgs, int& argCount, const char* context, int lineNumber)
    {
        argCount = 0;
        // Adding a dummy string to avoid file parsing error
        args[argCount++] = (char*)"x265";
        return tokenizeConfigFileArgs(start, args, maxArgs, argCount, context) &&
            !rejectCliExitRequest(argCount, args, context, lineNumber);
    }

    static bool rewindConfigFile(FILE* configFile, const char* context)
    {
        if (!configFile || !context)
            return false;

        clearerr(configFile);
        if (std::fseek(configFile, 0, SEEK_SET))
        {
            x265_log(nullptr, X265_LOG_ERROR, "Unable to rewind %s\n", context);
            return false;
        }
        return true;
    }

    static bool parseCliInt32Token(const char* token, int32_t& value)
    {
        bool bError = false;
        int parsedValue = x265_atoi(token, bError);
        if (bError)
            return false;

        value = parsedValue;
        return true;
    }

    static bool validateViewLayerLimits(x265_param* param, int& numLayers)
    {
        if (!param)
            return false;

        if (param->numViews < 1 || param->numViews > MAX_VIEWS)
        {
            x265_log(param, X265_LOG_ERROR, "numViews must be between 1 and %d in this build\n", MAX_VIEWS);
            return false;
        }

        if (param->numScalableLayers < 1 || param->numScalableLayers > MAX_SCALABLE_LAYERS)
        {
            x265_log(param, X265_LOG_ERROR, "numScalableLayers must be between 1 and %d in this build\n", MAX_SCALABLE_LAYERS);
            return false;
        }

        if (param->numViews > 1 && param->numScalableLayers > 1)
        {
            x265_log(param, X265_LOG_ERROR, "alpha and multiview cannot be enabled together in this build\n");
            return false;
        }

        numLayers = param->numViews > 1 ? param->numViews : (param->numScalableLayers > 1) ? param->numScalableLayers : 1;
        if (numLayers < 1 || numLayers > MAX_LAYERS)
        {
            x265_log(param, X265_LOG_ERROR, "Derived numLayers (%d) exceeds the build limit of %d\n", numLayers, MAX_LAYERS);
            return false;
        }

        return true;
    }

    static bool parseQpFileLine(char* line, int32_t& num, char& type, int32_t& qp)
    {
        if (!line)
            return false;

        char* scan = line;
        while (std::isspace((unsigned char)*scan))
            scan++;
        if (!*scan)
            return false;

        char* frameToken = scan;
        while (*scan && !std::isspace((unsigned char)*scan))
            scan++;
        if (!*scan)
            return false;
        *scan++ = '\0';

        while (std::isspace((unsigned char)*scan))
            scan++;
        if (!scan[0] || std::isspace((unsigned char)scan[0]))
            return false;
        char parsedType = *scan++;

        if (*scan && !std::isspace((unsigned char)*scan))
            return false;
        while (std::isspace((unsigned char)*scan))
            scan++;

        int32_t parsedNum = 0;
        if (!parseCliInt32Token(frameToken, parsedNum))
            return false;

        if (!*scan || *scan == '#')
        {
            num = parsedNum;
            type = parsedType;
            qp = -1;
            return true;
        }

        char* qpToken = scan;
        while (*scan && !std::isspace((unsigned char)*scan))
            scan++;
        if (*scan)
        {
            *scan++ = '\0';
            while (std::isspace((unsigned char)*scan))
                scan++;
            if (*scan == '#')
                *scan = '\0';
            else if (*scan)
                return false;
        }

        int32_t parsedQp = 0;
        if (!parseCliInt32Token(qpToken, parsedQp))
            return false;

        num = parsedNum;
        type = parsedType;
        qp = parsedQp;
        return true;
    }

    static bool isQpFileSkippableLine(const char* line)
    {
        if (!line)
            return false;

        const char* scan = line;
        while (std::isspace((unsigned char)*scan))
            scan++;
        return !*scan || *scan == '#';
    }

    static bool parseCliIntOptarg(const char* optarg, int& value)
    {
        bool bError = false;
        int parsedValue = x265_atoi(optarg, bError);
        if (bError || parsedValue < 0)
            return false;

        value = parsedValue;
        return true;
    }

    static bool isRecognizedOutputBitDepth(int depth)
    {
        return depth == 8 || depth == 10 || depth == 12;
    }

    static bool prepareCliApiFromOptions(int argc, char** argv, const x265_api*& api)
    {
        int outputBitDepth = 0;
        bool explicitOutputDepth = false;
        const char* profile = nullptr;
        for (optind = 0;;)
        {
            int c = getopt_long(argc, argv, short_options, long_options, nullptr);
            if (c == -1)
                break;
            else if (c == 'D')
            {
                int parsedOutputBitDepth = 0;
                bool bOutputBitDepthError = !parseCliIntOptarg(optarg, parsedOutputBitDepth) ||
                                            !isRecognizedOutputBitDepth(parsedOutputBitDepth);
                if (bOutputBitDepthError)
                    return false;
                explicitOutputDepth = true;
                outputBitDepth = parsedOutputBitDepth;
            }
            else if (c == 'P')
                profile = optarg;
        }

        if (!outputBitDepth && profile)
        {
            /* try to derive the output bit depth from the requested profile */
            if (std::strstr(profile, "10"))
                outputBitDepth = 10;
            else if (std::strstr(profile, "12"))
                outputBitDepth = 12;
            else
                outputBitDepth = 8;
        }

        api = x265_api_get(outputBitDepth);
        if (!api)
        {
            if (explicitOutputDepth)
                return false;
            x265_log(nullptr, X265_LOG_WARNING, "falling back to default bit-depth\n");
            api = x265_api_get(0);
        }
        return true;
    }

    static void printVersion(x265_param *param, const x265_api* api)
    {
        x265_log(param, X265_LOG_INFO, "HEVC encoder version %s\n", api->version_str);
        x265_log(param, X265_LOG_INFO, "build info %s\n", api->build_info_str);
    }

    static void showHelp(x265_param *param)
    {
        int level = param->logLevel;

#define OPT(value) (value ? "enabled" : "disabled")
#define H0 std::printf
#define H1 if (level >= X265_LOG_DEBUG) std::printf

        H0("\nSyntax: x265 [options] infile [-o] outfile\n");
        H0("    infile can be YUV or Y4M\n");
        H0("    outfile is raw HEVC bitstream\n");
        H0("\nExecutable Options:\n");
        H0("-h/--help                        Show this help text and exit\n");
        H0("   --fullhelp                    Show all options and exit\n");
        H0("   --with-output-lock FILE... -- PROGRAM ARGS...  Read transactional outputs while holding their directory locks\n");
        H0("-V/--version                     Show version info and exit\n");
        H0("\nOutput Options:\n");
        H0("-o/--output <filename>           Bitstream output file name\n");
        H0("-D/--output-depth 8|10|12        Output bit depth (also internal bit depth). Default %d\n", param->internalBitDepth);
        H0("   --log-level <string>          Logging level: none error warning info debug full. Default %s\n", X265_NS::logLevelNames[param->logLevel + 1]);
        H0("   --log-file <filename>         Append general encoder log output to a file\n");
        H0("   --log-file-level <string>     Logging level for the general log file. Default %s\n", X265_NS::logLevelNames[param->logfLevel + 1]);
        H0("   --no-progress                 Disable CLI progress reports\n");
        H0("   --progress-file <filename>    Write periodic JSON progress updates to a file\n");
        H0("   --stylish                     Enable x264-style compact CLI progress output\n");
        H0("   --csv <filename>              Comma separated log file, if csv-log-level > 0 frame level statistics, else one line per run\n");
        H0("   --csv-log-level <integer>     Level of csv logging, if csv-log-level > 0 frame level statistics, else one line per run: 0-2\n");
        H0("\nInput Options:\n");
        H0("   --input <filename>            Raw YUV or Y4M input file name. `-` for stdin\n");
        H1("   --y4m                         Force parsing of input stream as YUV4MPEG2 regardless of file extension\n");
        H0("   --fps <float|rational>        Source frame rate (float or num/denom), auto-detected if Y4M\n");
        H0("   --input-res WxH               Source picture size [w x h], auto-detected if Y4M\n");
        H1("   --input-depth <integer>       Bit-depth of input file. Default 8\n");
        H1("   --input-csp <string>          Chroma subsampling, auto-detected if Y4M\n");
        H1("                                 0 - i400 (4:0:0 monochrome)\n");
        H1("                                 1 - i420 (4:2:0 default)\n");
        H1("                                 2 - i422 (4:2:2)\n");
        H1("                                 3 - i444 (4:4:4)\n");
#if ENABLE_HDR10_PLUS
        H0("   --dhdr10-info <filename>      JSON file containing the Creative Intent Metadata to be encoded as Dynamic Tone Mapping\n");
        H0("   --[no-]dhdr10-opt             Insert tone mapping SEI only for IDR frames and when the tone mapping information changes. Default disabled\n");
#endif
        H0("   --dolby-vision-profile <float|integer> Specifies Dolby Vision profile ID. Currently, only profile 5, profile 8.1 and profile 8.2 are enabled. Specified as '5' or '50'. Default 0 (disabled).\n");
        H0("   --dolby-vision-rpu <filename> File containing Dolby Vision RPU metadata.\n"
            "                                 If given, x265's Dolby Vision metadata parser will fill the RPU field of input pictures with the metadata read from the file. Default null (disabled).\n");
        H0("   --nalu-file <filename>        Text file containing SEI messages in the following format : <POC><space><PREFIX><space><NAL UNIT TYPE>/<SEI TYPE><space><SEI Payload>\n");
        H0("-f/--frames <integer>            Maximum number of frames to encode. Default all\n");
        H0("   --seek <integer>              First frame to encode\n");
        H1("   --[no-]interlace <bff|tff>    Indicate input pictures are interlace fields in temporal order. Default progressive\n");
        H0("   --[no-]field                  Enable or disable field coding. Default %s\n", OPT(param->bField));
        H1("   --dither                      Enable dither if downscaling to 8 bit pixels. Default disabled\n");
        H0("   --[no-]copy-pic               Copy buffers of input picture in the frame. Default %s\n", OPT(param->bCopyPicToFrame));
        H0("\nQuality reporting metrics:\n");
        H0("   --[no-]ssim                   Enable reporting SSIM metric scores. Default %s\n", OPT(param->bEnableSsim));
        H0("   --[no-]psnr                   Enable reporting PSNR metric scores. Default %s\n", OPT(param->bEnablePsnr));
        H0("\nProfile, Level, Tier:\n");
        H0("-P/--profile <string>            Enforce an encode profile: main, main10, mainstillpicture\n");
        H0("   --level-idc <integer|float>   Force a minimum required decoder level (as '5.0' or '50')\n");
        H0("   --[no-]high-tier              If a decoder level is specified, this modifier selects the High tier of that level\n");
        H0("   --uhd-bd                      Enable UHD Bluray compatibility support\n");
        H0("   --[no-]allow-non-conformance  Allow the encoder to generate profile NONE bitstreams. Default %s\n", OPT(param->bAllowNonConformance));
        H0("\nThreading, performance:\n");
        H0("   --pools <integer,...>         Comma-separated thread count per thread pool (pool per NUMA node)\n");
        H0("                                 '-' implies no threads on node, '+' implies one thread per core on node\n");
        H0("-F/--frame-threads <integer>     Number of concurrently encoded frames. 0: auto-determined by core count\n");
        H0("   --[no-]wpp                    Enable Wavefront Parallel Processing. Default %s\n", OPT(param->bEnableWavefront));
        H0("   --[no-]slices <integer>       Enable Multiple Slices feature. Default %d\n", param->maxSlices);
        H0("   --[no-]pmode                  Parallel mode analysis. Deprecated from release 4.1. Default %s\n", OPT(param->bDistributeModeAnalysis));
        H0("   --[no-]pme                    Parallel motion estimation. Deprecated from release 4.1. Default %s\n", OPT(param->bDistributeMotionEstimation));
        H0("   --[no-]threaded-me            Enables standalone multi-threaded module for motion estimation at CTU level. Default %s\n", OPT(param->bThreadedME));
        H0("   --[no-]asm <bool|int|string>  Override CPU detection. Default: auto\n");
        H0("\nPresets:\n");
        H0("-p/--preset <string>             Trade off performance for compression efficiency. Default medium\n");
        H0("                                 ultrafast, superfast, veryfast, faster, fast, medium, slow, slower, veryslow, or placebo\n");
        H0("-t/--tune <string>               Tune the settings for a particular type of source or situation:\n");
        H0("             (mid bitrate anime) littlepox/lp, (slower) littlepox++/lp++,\n");
        H0("  (high bitrate anime BD / film) vcb-s/vcbs,   (slower) vcb-s++/vcbs++,\n");
        H0("                                 psnr, ssim, grain, zerolatency, fastdecode\n");
        H0("\nQuad-Tree size and depth:\n");
        H0("-s/--ctu <64|32|16>              Maximum CU size (WxH). Default %d\n", param->maxCUSize);
        H0("   --min-cu-size <64|32|16|8>    Minimum CU size (WxH). Default %d\n", param->minCUSize);
        H0("   --max-tu-size <32|16|8|4>     Maximum TU size (WxH). Default %d\n", param->maxTUSize);
        H0("   --tu-intra-depth <integer>    Max TU recursive depth for intra CUs. Default %d\n", param->tuQTMaxIntraDepth);
        H0("   --tu-inter-depth <integer>    Max TU recursive depth for inter CUs. Default %d\n", param->tuQTMaxInterDepth);
        H0("   --limit-tu <0..4>             Enable early exit from TU recursion for inter-coded blocks. Default %d\n", param->limitTU);
        H0("\nAnalysis:\n");
        H0("   --rd <1..6>                   Level of RDO in mode decision 1:least....6:full RDO. Default %d\n", param->rdLevel);
        H0("   --[no-]psy-rd <0..5.0>        Strength of psycho-visual rate-distortion optimization, 0 to disable. Default %.1f\n", param->psyRd);
        H0("   --[no-]rdoq-level <0|1|2>     Level of RDO in quantization\n"
           "                                  - 0:none.\n"
           "                                  - 1:levels.\n"
           "                                  - 2:levels & coding groups.\n"
           "                                 Default %d\n", param->rdoqLevel);
        H0("   --[no-]psy-rdoq <0..50.0>     Strength of psycho-visual optimization in RDO quantization, 0 to disable. Default %.1f\n", param->psyRdoq);
        H0("   --psy-bscale <0..300>         Scaling of psycho-visual optimization in RDO quantization for B-slice. Default %d\n", param->psyScaleB);
        H0("   --psy-pscale <0..300>         Scaling of psycho-visual optimization in RDO quantization for P-slice. Default %d\n", param->psyScaleP);
        H0("   --psy-iscale <0..300>         Scaling of psycho-visual optimization in RDO quantization for I-slice. Default %d\n", param->psyScaleI);
        H0("   --dynamic-rd <0..4.0>         Strength of dynamic RD, 0 to disable. Default %.2f\n", param->dynamicRd);
        H0("   --[no-]ssim-rd                Enable ssim rate-distortion optimization, 0 to disable. Default %s\n", OPT(param->bSsimRd));
        H0("   --[no-]rd-refine              Enable QP-based RD refinement for rd levels 5 and 6. Default %s\n", OPT(param->bEnableRdRefine));
        H0("   --[no-]early-skip             Enable early SKIP detection. Default %s\n", OPT(param->bEnableEarlySkip));
        H0("   --rskip <Integer>             Enable recursion skip for an early exit from CTU analysis during inter-prediction.\n"
           "                                     - 0: disabled.\n"
           "                                     - 1: exit using RD cost & CU homogeneity.\n"
           "                                     - 2: exit using CU edge density.\n"
           "                                 Default %d\n", param->recursionSkipMode);
        H1("   --rskip-edge-threshold        Threshold in terms of percentage (an integer of range [0,100]) for minimum edge density in CU's used to prune the recursion depth.\n");
        H1("                                 Applicable only to rskip mode 2. Value is preset dependent. Default: %.f\n", param->edgeVarThreshold*100.0f);
        H1("   --[no-]tskip-fast             Enable fast intra transform skipping. Default %s\n", OPT(param->bEnableTSkipFast));
        H1("   --[no-]splitrd-skip           Enable skipping split RD analysis when sum of split CU rdCost larger than one split CU rdCost for Intra CU. Default %s\n", OPT(param->bEnableSplitRdSkip));
        H1("   --nr-intra <integer>          An integer value in range of 0 to 2000, which denotes strength of noise reduction in intra CUs. Default 0\n");
        H1("   --nr-inter <integer>          An integer value in range of 0 to 2000, which denotes strength of noise reduction in inter CUs. Default 0\n");
        H0("   --ctu-info <integer>          Enable receiving ctu information asynchronously and determine the reaction to the CTU information (0, 1, 2, 4, 6) Default 0\n"
            "                                    - 1: force the partitions if CTU information is present\n"
            "                                    - 2: functionality of (1) and reduce qp if CTU information has changed\n"
            "                                    - 4: functionality of (1) and force Inter modes when CTU Information has changed, merge/skip otherwise\n"
            "                                    Enable this option only when planning to invoke the API function x265_encoder_ctu_info to copy ctu-info asynchronously\n");
        H0("\nCoding tools:\n");
        H0("-w/--[no-]weightp                Enable weighted prediction in P slices. Default %s\n", OPT(param->bEnableWeightedPred));
        H0("   --[no-]weightb                Enable weighted prediction in B slices. Default %s\n", OPT(param->bEnableWeightedBiPred));
        H0("   --[no-]cu-lossless            Consider lossless mode in CU RDO decisions. Default %s\n", OPT(param->bCULossless));
        H0("   --[no-]signhide               Hide sign bit of one coeff per TU (rdo). Default %s\n", OPT(param->bEnableSignHiding));
        H1("   --[no-]tskip                  Enable intra 4x4 transform skipping. Default %s\n", OPT(param->bEnableTransformSkip));
        H0("\nTemporal / motion search options:\n");
        H0("   --max-merge <1..5>            Maximum number of merge candidates. Default %d\n", param->maxNumMergeCand);
        H0("   --ref <integer>               max number of L0 references to be allowed (1 .. 16) Default %d\n", param->maxNumReferences);
        H0("   --limit-refs <0|1|2|3>        Limit references per depth (1) or CU (2) or both (3). Default %d\n", param->limitReferences);
        H0("   --me <string>                 Motion search method dia hex umh star full. Default %d\n", param->searchMethod);
        H0("-m/--subme <integer>             Amount of subpel refinement to perform (0:least .. 7:most). Default %d \n", param->subpelRefine);
        H0("   --merange <integer>           Motion search range. Default %d\n", param->searchRange);
        H0("   --[no-]rect                   Enable rectangular motion partitions Nx2N and 2NxN. Default %s\n", OPT(param->bEnableRectInter));
        H0("   --[no-]amp                    Enable asymmetric motion partitions, requires --rect. Default %s\n", OPT(param->bEnableAMP));
        H0("   --[no-]limit-modes            Limit rectangular and asymmetric motion predictions. Default %d\n", param->limitModes);
        H1("   --[no-]temporal-mvp           Enable temporal MV predictors. Default %s\n", OPT(param->bEnableTemporalMvp));
        H1("   --[no-]hme                    Enable Hierarchical Motion Estimation. Default %s\n", OPT(param->bEnableHME));
        H1("   --hme-search <string>         Motion search-method for HME L0,L1 and L2. Default(L0,L1,L2) is %d,%d,%d\n", param->hmeSearchMethod[0], param->hmeSearchMethod[1], param->hmeSearchMethod[2]);
        H1("   --hme-range <int>,<int>,<int> Motion search-range for HME L0,L1 and L2. Default(L0,L1,L2) is %d,%d,%d\n", param->hmeRange[0], param->hmeRange[1], param->hmeRange[2]);
        H0("\nSpatial / intra options:\n");
        H0("   --[no-]strong-intra-smoothing Enable strong intra smoothing for 32x32 blocks. Default %s\n", OPT(param->bEnableStrongIntraSmoothing));
        H0("   --[no-]constrained-intra      Constrained intra prediction (use only intra-coded reference pixels) Default %s\n", OPT(param->bEnableConstrainedIntra));
        H0("   --[no-]b-intra                Enable intra in B frames in veryslow presets. Default %s\n", OPT(param->bIntraInBFrames));
        H0("   --[no-]fast-intra             Enable faster search method for angular intra predictions. Default %s\n", OPT(param->bEnableFastIntra));
        H0("   --rdpenalty <0..2>            penalty for 32x32 intra TU in non-I slices. 0:disabled 1:RD-penalty 2:maximum. Default %d\n", param->rdPenalty);
        H0("\nSlice decision options:\n");
        H0("   --[no-]open-gop               Enable open-GOP, allows I slices to be non-IDR. Default %s\n", OPT(param->bOpenGOP));
        H0("   --cra-nal                     Force nal type to CRA to all frames except the first frame, works only with keyint 1. Default %s\n", OPT(param->craNal));
        H0("-I/--keyint <integer>            Max IDR period in frames. -1 for infinite-gop. Default %d\n", param->keyframeMax);
        H0("-i/--min-keyint <integer>        Scenecuts closer together than this are coded as I, not IDR. Default: auto\n");
        H0("   --gop-lookahead <integer>     Extends gop boundary if a scenecut is found within this from keyint boundary. Default 0\n");
        H0("   --no-scenecut                 Disable adaptive I-frame decision\n");
        H0("   --scenecut <integer>          How aggressively to insert extra I-frames. Default %d\n", param->scenecutThreshold);
        H1("   --scenecut-bias <0..100.0>    Bias for scenecut detection. Default %.2f\n", param->scenecutBias);
        H0("   --hist-scenecut               Enables histogram-based scene-cut detection using a histogram-based algorithm.\n");
        H0("   --no-hist-scenecut            Disables histogram-based scene-cut detection using a histogram-based algorithm.\n");
        H0("   --[no-]fades                  Enable detection and handling of fade-in regions. Default %s\n", OPT(param->bEnableFades));
        H1("   --scenecut-aware-qp <0..3>    Enable increasing QP for frames inside the scenecut window around scenecut. Default %s\n", OPT(param->bEnableSceneCutAwareQp));
        H1("                                 0 - Disabled\n");
        H1("                                 1 - Forward masking\n");
        H1("                                 2 - Backward masking\n");
        H1("                                 3 - Bidirectional masking\n");
        H1("   --masking-strength <string>   Comma separated values which specify the duration and offset for the QP increment for inter-frames when scenecut-aware-qp is enabled.\n");
        H1("   --scenecut-qp-config <file>   File containing scenecut-aware-qp mode, window duration and offsets settings required for the masking. Works only with --pass 2\n");
        H0("   --radl <integer>              Number of RADL pictures allowed in front of IDR. Default %d\n", param->radl);
        H0("   --intra-refresh               Use Periodic Intra Refresh instead of IDR frames\n");
        H0("   --rc-lookahead <integer>      Number of frames for frame-type lookahead (determines encoder latency) Default %d\n", param->lookaheadDepth);
        H1("   --lookahead-slices <0..16>    Number of slices to use per lookahead cost estimate. Default %d\n", param->lookaheadSlices);
        H0("   --lookahead-threads <integer> Number of threads to be dedicated to perform lookahead only. Default %d\n", param->lookaheadThreads);
        H0("-b/--bframes <0..16>             Maximum number of consecutive b-frames. Default %d\n", param->bframes);
        H1("   --bframe-bias <integer>       Bias towards B frame decisions. Default %d\n", param->bFrameBias);
        H0("   --b-adapt <0..2>              0 - none, 1 - fast, 2 - full (trellis) adaptive B frame scheduling. Default %d\n", param->bFrameAdaptive);
        H0("   --[no-]b-pyramid              Use B-frames as references. Default %s\n", OPT(param->bBPyramid));
        H1("   --qpfile <string>             Force frametypes and QPs for some or all frames\n");
        H1("                                 Format of each line: framenumber frametype QP\n");
        H1("                                 QP is optional (none lets x265 choose). Frametypes: I,i,K,P,B,b.\n");
        H1("                                 QPs are restricted by qpmin/qpmax.\n");
        H1("   --force-flush <integer>       Force the encoder to flush frames. Default %d\n", param->forceFlush);
        H1("                                 0 - flush the encoder only when all the input pictures are over.\n");
        H1("                                 1 - flush all the frames even when the input is not over. Slicetype decision may change with this option.\n");
        H1("                                 2 - flush the slicetype decided frames only.\n");
        H0("   --[no-]-hrd-concat            Set HRD concatenation flag for the first keyframe in the buffering period SEI. Default %s\n", OPT(param->bEnableHRDConcatFlag));
        H0("\nRate control, Adaptive Quantization:\n");
        H0("   --bitrate <integer>           Target bitrate (kbps) for ABR (implied). Default %d\n", param->rc.bitrate);
        H1("-q/--qp <integer>                QP for P slices in CQP mode (implied). --ipratio and --pbration determine other slice QPs\n");
        H0("   --crf <float>                 Quality-based VBR (0-51). Default %.1f\n", param->rc.rfConstant);
        H1("   --[no-]lossless               Enable lossless: bypass transform, quant and loop filters globally. Default %s\n", OPT(param->bLossless));
        H1("   --crf-max <float>             With CRF+VBV, limit RF to this value. Default %f\n", param->rc.rfConstantMax);
        H1("                                 May cause VBV underflows!\n");
        H1("   --crf-min <float>             With CRF+VBV, limit RF to this value. Default %f\n", param->rc.rfConstantMin);
        H1("                                 this specifies a minimum rate factor value for encode!\n");
        H0("   --vbv-maxrate <integer>       Max local bitrate (kbit/s). Default %d\n", param->rc.vbvMaxBitrate);
        H0("   --vbv-bufsize <integer>       Set size of the VBV buffer (kbit). Default %d\n", param->rc.vbvBufferSize);
        H0("   --vbv-init <float>            Initial VBV buffer occupancy (fraction of bufsize or in kbits). Default %.2f\n", param->rc.vbvBufferInit);
        H0("   --vbv-end <float>             Final VBV buffer emptiness (fraction of bufsize or in kbits). Default 0 (disabled)\n");
        H0("   --min-vbv-fullness <double>   Minimum VBV fullness percentage to be maintained. Default %.2f\n", param->minVbvFullness);
        H0("   --max-vbv-fullness <double>   Maximum VBV fullness percentage to be maintained. Default %.2f\n", param->maxVbvFullness);
        H0("   --vbv-end-fr-adj <float>      Frame from which qp has to be adjusted to achieve final decode buffer emptiness. Default 0\n");
        H0("   --chunk-start <integer>       First frame of the chunk. Default 0 (disabled)\n");
        H0("   --chunk-end <integer>         Last frame of the chunk. Default 0 (disabled)\n");
        H0("   --pass                        Multi pass rate control.\n"
            "                                   - 1 : First pass, creates stats file\n"
            "                                   - 2 : Last pass, does not overwrite the stats file\n"
            "                                   - 3 : Nth pass, overwrites the stats file\n");
        H0("   --[no-]multi-pass-opt-analysis   Refine analysis in 2 pass based on analysis information from pass 1\n");
        H0("   --[no-]multi-pass-opt-distortion Use distortion of CTU from pass 1 to refine qp in 2 pass\n");
        H0("   --[no-]vbv-live-multi-pass    Enable real-time VBV in rate control 2 pass. Default %s\n", OPT(param->bliveVBV2pass));
        H0("   --stats                       Filename for stats file in multipass pass rate control. Default x265_2pass.log\n");
        H0("   --[no-]analyze-src-pics       Motion estimation uses source frame planes. Default disable\n");
        H0("   --[no-]slow-firstpass         Enable a slow first pass in a multipass rate control mode. Default %s\n", OPT(param->rc.bEnableSlowFirstPass));
        H0("   --[no-]strict-cbr             Enable stricter conditions and tolerance for bitrate deviations in CBR mode. Default %s\n", OPT(param->rc.bStrictCbr));
        H0("   --analysis-save <filename>    Dump analysis info into the specified file. Default Disabled\n");
        H0("   --analysis-load <filename>    Load analysis buffers from the file specified. Default Disabled\n");
        H0("   --analysis-reuse-file <filename>    Specify the file name used for either dumping or reading analysis data. Default x265_analysis.dat\n");
        H0("   --analysis-save-reuse-level <1..10> Indicates the amount of analysis info stored in save mode, 1:least..10:most. Default %d\n", param->analysisSaveReuseLevel);
        H0("   --analysis-load-reuse-level <1..10> Indicates the amount of analysis info reused in load mode, 1:least..10:most. Default %d\n", param->analysisLoadReuseLevel);
        H0("   --refine-analysis-type <string>     Reuse analysis information received through API call. Supported options are AVC and HEVC. Default disabled - %d\n", param->bAnalysisType);
        H0("   --scale-factor <int>          Specify the factor by which the input video is scaled down for analysis save mode. Default %d\n", param->scaleFactor);
        H0("   --refine-intra <0..4>         Enable intra-refinement for encode that uses analysis-load.\n"
            "                                    - 0 : Forces both mode and depth from the save encode.\n"
            "                                    - 1 : Functionality of (0) + evaluate all intra modes at min-cu-size's depth when current depth is one smaller than min-cu-size's depth.\n"
            "                                    - 2 : Functionality of (1) + irrespective of size evaluates all angular modes when the save encode decides the best mode as angular.\n"
            "                                    - 3 : Functionality of (1) + irrespective of size evaluates all intra modes.\n"
            "                                    - 4 : Re-evaluate all intra blocks, does not reuse data from save encode.\n"
            "                                Default:%d\n", param->intraRefine);
        H0("   --refine-inter <0..3>         Enable inter refinement for encode that uses analysis-load.\n"
            "                                    - 0 : Forces both mode and depth from the save encode.\n"
            "                                    - 1 : Functionality of (0) + evaluate all inter modes at min-cu-size's depth when current depth is one smaller than\n"
            "                                          min-cu-size's depth. When save encode decides the current block as skip(for all sizes) evaluate skip/merge.\n"
            "                                    - 2 : Functionality of (1) + irrespective of size restricts the modes evaluated when specific modes are decided as the best mode by the save encode.\n"
            "                                    - 3 : Functionality of (1) + irrespective of size evaluates all inter modes.\n"
            "                                Default:%d\n", param->interRefine);
        H0("   --[no-]dynamic-refine         Dynamically changes refine-inter level for each CU. Default %s\n", OPT(param->bDynamicRefine));
        H0("   --refine-mv <1..3>            Enable mv refinement for load mode. Default %d\n", param->mvRefine);
        H0("   --refine-ctu-distortion       Store/normalize ctu distortion in analysis-save/load.\n"
            "                                    - 0 : Disabled.\n"
            "                                    - 1 : Store/Load ctu distortion to/from the file specified in analysis-save/load.\n"
            "                                Default 0 - Disabled\n");
        H0("   --aq-mode <integer>           Mode for Adaptive Quantization\n"
           "                                   - 0:none\n"
           "                                   - 1:uniform AQ\n"
           "                                   - 2:auto variance\n"
           "                                   - 3:auto variance with bias to dark scenes\n"
           "                                   - 4:auto variance with edge information\n"
           "                                   - 5:auto variance with edge information and bias to dark scenes\n"
           "                                 Default %d\n", param->rc.aqMode);
        H0("   --[no-]hevc-aq                Mode for HEVC Adaptive Quantization. Default %s\n", OPT(param->rc.hevcAq));
        H0("   --[no-]limit-aq1              Use QP offset determined by aq-mode 1 as hard upper limit on QP offset allowed in aq-mode 2-5. Default is %s\n", OPT(param->rc.limitAq1));
        H0("   --aq-strength <float>         Reduces blocking and blurring in flat and textured areas (0 to 3.0). Default %.2f\n", param->rc.aqStrength);
        H0("   --aq-bias-strength <float>    Sets the bias to dark strength in AQ modes 3 and 5. Default %.2f\n", param->rc.aqBiasStrength);
        H0("   --[no-]aq-fast-edge          Skip Gaussian blur before edge detection in AQ modes 4 and 5. Default %s\n", OPT(param->rc.aqFastEdge));
        H0("   --limit-aq1-strength <float>  Sets the aq-strength aq-mode 1 when limit-aq1 is enabled (0 to 3.0). Default %.2f\n", param->rc.limitAq1Strength);
        H0("   --qp-adaptation-range <float> Delta QP range by QP adaptation based on a psycho-visual model (1.0 to 6.0). Default %.2f\n", param->rc.qpAdaptationRange);
        H0("   --[no-]aq-motion              Block level QP adaptation based on the relative motion between the block and the frame. Default %s\n", OPT(param->bAQMotion));
        H1("   --[no-]sbrc                   Enables the segment based rate control. Default %s\n", OPT(param->bEnableSBRC));
        H0("   --qg-size <int>               Specifies the size of the quantization group (64, 32, 16, 8). Default %d\n", param->rc.qgSize);
        H0("\nFoveated encoding options (gaze-contingent per-QG QP mapping):\n");
        H0("   --fovea-gaze <x,y>            Static gaze fixation in pixels (e.g. 960,540 for center).\n");
        H0("   --fovea-delta <float>         Max QP offset at periphery (0=disabled, range 5..40). Default 0.\n");
        H0("   --fovea-sigma <float>         Gaussian sigma in pixels (0=auto: 95px = 2.5 deg @ 60cm/24in). Default 0.\n");
        H0("   --fovea-gaze-file <path>      Per-frame gaze file (format: 'frame_num x y', one per line). Overrides --fovea-gaze.\n");
        H0("   --[no-]cutree                 Enable cutree for Adaptive Quantization. Default %s\n", OPT(param->rc.cuTree));
        H1("   --cutree-strength <float>     CU-tree strength [0,3]; -1 derives it from qcomp and hevc-aq. Default -1\n");
        H1("   --cutree-minqpoffs <float>    Sets a hard lower limit on cutree QP offset. Default %.2f\n", param->rc.cuTreeMinQpOffset);
        H1("   --cutree-maxqpoffs <float>    Sets a hard upper limit on cutree QP offset. Default %.2f\n", param->rc.cuTreeMaxQpOffset);
        H0("   --[no-]rc-grain               Enable rate-control mode to handle grains specifically. Turned on with tune grain. Default %s\n", OPT(param->rc.bEnableGrain));
        H1("   --ipratio <float>             QP factor between I and P. Default %.2f\n", param->rc.ipFactor);
        H1("   --pbratio <float>             QP factor between P and B. Default %.2f\n", param->rc.pbFactor);
        H1("   --qcomp <float>               Weight given to predicted complexity. Default %.2f\n", param->rc.qCompress);
        H1("   --qscale-mode <integer>       Overrides how ratecontrol estimates qScale. Default %d\n", param->rc.qScaleMode);
        H1("   --qpstep <integer>            The maximum single adjustment in QP allowed to rate control. Default %d\n", param->rc.qpStep);
        H1("   --qpmin <integer>             sets a hard lower limit on QP allowed to ratecontrol. Default %d\n", param->rc.qpMin);
        H1("   --qpmax <integer>             sets a hard upper limit on QP allowed to ratecontrol. Default %d\n", param->rc.qpMax);
        H0("   --[no-]const-vbv              Enable consistent vbv. Turned on with tune grain. Default %s\n", OPT(param->rc.bEnableConstVbv));
        H1("   --cbqpoffs <integer>          Chroma Cb QP Offset [-12..12]. Default %d\n", param->cbQpOffset);
        H1("   --crqpoffs <integer>          Chroma Cr QP Offset [-12..12]. Default %d\n", param->crQpOffset);
        H1("   --scaling-list <string>       Specify a file containing HM style quant scaling lists or 'default' or 'off'. Default: off\n");
        H1("   --zones <zone0>/<zone1>/...   Tweak the bitrate of regions of the video\n");
        H1("                                 Each zone is of the form\n");
        H1("                                   <start frame>,<end frame>,<option>\n");
        H1("                                   where <option> is either\n");
        H1("                                       q=<integer> (force QP)\n");
        H1("                                   or  b=<float> (bitrate multiplier)\n");
        H0("   --zonefile <filename>         Zone file containing the zone boundaries and the parameters to be reconfigured.\n");
        H0("   --no-zonefile-rc-init         This allows the use of rate-control history across zones in zonefile.\n");
        H1("   --lambda-file <string>        Specify a file containing replacement values for the lambda tables\n");
        H1("                                 MAX_MAX_QP+1 floats for lambda table, then again for lambda2 table\n");
        H1("                                 Blank lines and lines starting with hash(#) are ignored\n");
        H1("                                 Comma is considered to be white-space\n");
        H0("   --max-ausize-factor <float>   This value controls the maximum AU size defined in the specification.\n");
        H0("                                 It represents the percentage of maximum AU size used. Default %.1f\n", param->maxAUSizeFactor);
        H0("\nLoop filters (deblock and SAO):\n");
        H0("   --[no-]deblock                Enable Deblocking Loop Filter, optionally specify tC: Beta offsets Default %s\n", OPT(param->bEnableLoopFilter));
        H0("   --[no-]sao                    Enable Sample Adaptive Offset. Default %s\n", OPT(param->bEnableSAO));
        H1("   --[no-]sao-non-deblock        Use non-deblocked pixels, else right/bottom boundary areas skipped. Default %s\n", OPT(param->bSaoNonDeblocked));
        H0("   --[no-]limit-sao              Limit Sample Adaptive Offset types. Default %s\n", OPT(param->bLimitSAO));
        H0("   --selective-sao <int>         Enable slice-level SAO filter. Default %d\n", param->selectiveSAO);
        H0("\nVUI options:\n");
        H0("   --sar <width:height|int>      Sample Aspect Ratio, the ratio of width to height of an individual pixel.\n");
        H0("                                 Choose from 0=undef, 1=1:1(\"square\"), 2=12:11, 3=10:11, 4=16:11,\n");
        H0("                                 5=40:33, 6=24:11, 7=20:11, 8=32:11, 9=80:33, 10=18:11, 11=15:11,\n");
        H0("                                 12=64:33, 13=160:99, 14=4:3, 15=3:2, 16=2:1 or custom ratio of <int:int>. Default %d\n", param->vui.aspectRatioIdc);
        H1("   --display-window <string>     Describe overscan cropping region as 'left,top,right,bottom' in pixels\n");
        H1("   --overscan <string>           Specify whether it is appropriate for decoder to show cropped region: unknown, show or crop. Default unknown\n");
        H0("   --videoformat <string>        Specify video format from unknown, component, pal, ntsc, secam, mac. Default unknown\n");
        H0("   --range <string>              Specify black level and range of luma and chroma signals as full or limited Default limited\n");
        H0("   --colorprim <string>          Specify color primaries from bt709, unknown, reserved, bt470m, bt470bg, smpte170m,\n");
        H0("                                 smpte240m, film, bt2020, smpte428, smpte431, smpte432. Default unknown\n");
        H0("   --transfer <string>           Specify transfer characteristics from bt709, unknown, reserved, bt470m, bt470bg, smpte170m,\n");
        H0("                                 smpte240m, linear, log100, log316, iec61966-2-4, bt1361e, iec61966-2-1,\n");
        H0("                                 bt2020-10, bt2020-12, smpte2084, smpte428, arib-std-b67. Default unknown\n");
        H1("   --colormatrix <string>        Specify color matrix setting from unknown, bt709, fcc, bt470bg, smpte170m,\n");
        H1("                                 smpte240m, gbr, ycgco, bt2020nc, bt2020c, smpte2085, chroma-derived-nc, chroma-derived-c, ictcp, ipt-pq-c2. Default unknown\n");
        H1("   --chromaloc <integer>         Specify chroma sample location (0 to 5). Default of %d\n", param->vui.chromaSampleLocTypeTopField);
        H0("   --master-display <string>     SMPTE ST 2086 master display color volume info SEI (HDR)\n");
        H0("                                    format: G(x,y)B(x,y)R(x,y)WP(x,y)L(max,min)\n");
        H0("   --max-cll <string>            Specify content light level info SEI as \"cll,fall\" (HDR).\n");
        H0("   --video-signal-type-preset <string>    Specify combinations of color primaries, transfer characteristics, color matrix, range of luma and chroma signals, and chroma sample location\n");
        H0("                                            format: <system-id>[:<color-volume>]\n");
        H0("                                            This has higher precedence than individual VUI parameters. If any individual VUI option is specified together with this,\n");
        H0("                                            which changes the values set corresponding to the system-id or color-volume, it will be discarded.\n");
        H0("                                            The color-volume can be used only with the system-id options BT2100_PQ_YCC, BT2100_PQ_ICTCP, and BT2100_PQ_RGB.\n");
        H0("                                            system-id options and their corresponding values:\n");
        H0("                                              BT601_525:       --colorprim smpte170m --transfer smpte170m --colormatrix smpte170m --range limited --chromaloc 0\n");
        H0("                                              BT601_626:       --colorprim bt470bg --transfer smpte170m --colormatrix bt470bg --range limited --chromaloc 0\n");
        H0("                                              BT709_YCC:       --colorprim bt709 --transfer bt709 --colormatrix bt709 --range limited --chromaloc 0\n");
        H0("                                              BT709_RGB:       --colorprim bt709 --transfer bt709 --colormatrix gbr --range limited\n");
        H0("                                              BT2020_YCC_NCL:  --colorprim bt2020 --transfer bt2020-10 --colormatrix bt709 --range limited --chromaloc 2\n");
        H0("                                              BT2020_RGB:      --colorprim bt2020 --transfer smpte2084 --colormatrix bt2020nc --range limited\n");
        H0("                                              BT2100_PQ_YCC:   --colorprim bt2020 --transfer smpte2084 --colormatrix bt2020nc --range limited --chromaloc 2\n");
        H0("                                              BT2100_PQ_ICTCP: --colorprim bt2020 --transfer smpte2084 --colormatrix ictcp --range limited --chromaloc 2\n");
        H0("                                              BT2100_PQ_RGB:   --colorprim bt2020 --transfer smpte2084 --colormatrix gbr --range limited\n");
        H0("                                              BT2100_HLG_YCC:  --colorprim bt2020 --transfer arib-std-b67 --colormatrix bt2020nc --range limited --chromaloc 2\n");
        H0("                                              BT2100_HLG_RGB:  --colorprim bt2020 --transfer arib-std-b67 --colormatrix gbr --range limited\n");
        H0("                                              FR709_RGB:       --colorprim bt709 --transfer bt709 --colormatrix gbr --range full\n");
        H0("                                              FR2020_RGB:      --colorprim bt2020 --transfer bt2020-10 --colormatrix gbr --range full\n");
        H0("                                              FRP3D65_YCC:     --colorprim smpte432 --transfer bt709 --colormatrix smpte170m --range full --chromaloc 1\n");
        H0("                                            color-volume options and their corresponding values:\n");
        H0("                                              P3D65x1000n0005: --master-display G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,5)\n");
        H0("                                              P3D65x4000n005:  --master-display G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(40000000,50)\n");
        H0("                                              BT2100x108n0005: --master-display G(8500,39850)B(6550,2300)R(34000,146000)WP(15635,16450)L(10000000,1)\n");
        H0("   --[no-]cll                    Emit content light level info SEI. Default %s\n", OPT(param->bEmitCLL));
        H0("   --[no-]hdr10                  Control dumping of HDR10 SEI packet. If max-cll or master-display has non-zero values, this is enabled. Default %s\n", OPT(param->bEmitHDR10SEI));
        H0("   --[no-]hdr10-opt              Block-level QP optimization for HDR10 content. Default %s.\n", OPT(param->bHDR10Opt));
        H0("   --min-luma <integer>          Minimum luma plane value of input source picture\n");
        H0("   --max-luma <integer>          Maximum luma plane value of input source picture\n");
        H0("\nBitstream options:\n");
        H0("   --[no-]repeat-headers         Emit SPS and PPS headers at each keyframe. Default %s\n", OPT(param->bRepeatHeaders));
        H0("   --[no-]info                   Emit SEI identifying encoder and parameters. Default %s\n", OPT(param->bEmitInfoSEI));
        H0("   --[no-]hrd                    Enable HRD parameters signaling. Default %s\n", OPT(param->bEmitHRDSEI));
        H0("   --[no-]idr-recovery-sei       Emit recovery point infor SEI at each IDR frame \n");
        H0("   --temporal-layers             Enable a temporal sublayer for unreferenced B frames. Default %s\n", OPT(param->bEnableTemporalSubLayers));
        H0("   --[no-]aud                    Emit access unit delimiters at the start of each access unit. Default %s\n", OPT(param->bEnableAccessUnitDelimiters));
        H0("   --[no-]eob                    Emit end of bitstream nal unit at the end of the bitstream. Default %s\n", OPT(param->bEnableEndOfBitstream));
        H0("   --[no-]eos                    Emit end of sequence nal unit at the end of every coded video sequence. Default %s\n", OPT(param->bEnableEndOfSequence));
        H1("   --hash <integer>              Decoded Picture Hash SEI 0: disabled, 1: MD5, 2: CRC, 3: Checksum. Default %d\n", param->decodedPictureHashSEI);
        H0("   --atc-sei <integer>           Emit the alternative transfer characteristics SEI message where the integer is the preferred transfer characteristic. Default disabled\n");
        H0("   --pic-struct <integer>        Set the picture structure and emit it in the picture timing SEI message. Values in the range 0..12. See D.3.3 of the HEVC spec. for a detailed explanation.\n");
        H0("   --log2-max-poc-lsb <integer>  Maximum of the picture order count\n");
        H0("   --[no-]vui-timing-info        Emit VUI timing information in the bitstream. Default %s\n", OPT(param->bEmitVUITimingInfo));
        H0("   --[no-]vui-hrd-info           Emit VUI HRD information in the bitstream. Default %s\n", OPT(param->bEmitVUIHRDInfo));
        H0("   --[no-]opt-qp-pps             Dynamically optimize QP in PPS (instead of default 26) based on QPs in previous GOP. Default %s\n", OPT(param->bOptQpPPS));
        H0("   --[no-]opt-ref-list-length-pps  Dynamically set L0 and L1 ref list length in PPS (instead of default 0) based on values in the last GOP. Default %s\n", OPT(param->bOptRefListLengthPPS));
        H0("   --[no-]multi-pass-opt-rps     Enable storing commonly used RPS in SPS in multi-pass mode. Default %s\n", OPT(param->bMultiPassOptRPS));
        H0("   --[no-]opt-cu-delta-qp        Optimize to signal consistent CU level delta QPs in the frame. Default %s\n", OPT(param->bOptCUDeltaQP));
        H1("\nReconstructed video options (debugging):\n");
        H1("-r/--recon <filename>            Reconstructed raw image YUV or Y4M output file name\n");
        H1("   --recon-depth <integer>       Bit-depth of reconstructed raw image file. Defaults to input bit depth, or 8 if Y4M\n");
        H1("   --recon-y4m-exec <string>     pipe reconstructed frames to Y4M viewer, ex:\"ffplay -i pipe:0 -autoexit\"\n");
        H0("   --lowpass-dct                 Use low-pass subband DCT approximation. Default %s\n", OPT(param->bLowPassDct));
        H0("   --[no-]frame-dup              Enable Frame duplication. Default %s\n", OPT(param->bEnableFrameDuplication));
        H0("   --dup-threshold <integer>     PSNR threshold for Frame duplication. Default %d\n", param->dupThreshold);
        H0("   --[no-]mcstf                  Enable GOP-based temporal filter. Default %d\n", param->bEnableTemporalFilter);
        H0("   --mcstf-ref-range <1..4>      Number of reference frames on either side for MCSTF. Default %d\n", param->mcstfFrameRange);
        H0("   --[no-]selective-mcstf        Skip MCSTF for GOPs estimated as clean (low noise). Default %d\n", param->bSelectiveMCSTF);
#if ENABLE_ALPHA
        H0("   --alpha                       Enable alpha channel support. Default %d\n", param->bEnableAlpha);
#endif
#if ENABLE_MULTIVIEW
        H0("   --num-views                   Number of Views for Multiview Encoding. Default %d\n", param->numViews);
        H0("   --format                      Format of the input video\n"
           "                                   - 0 : normal\n"
           "                                   - 1 : side-by-side\n"
           "                                   - 2 : over-under\n"
           "                                 Default %d\n", param->format);
        H0("   --multiview-config            Configuration file for Multiview Encoding\n");
#endif
#if ENABLE_SCC_EXT
        H0("   --scc <integer>               Enable screen content coding\n"
           "                                  - 0: Disabled\n"
           "                                  - 1: Intrablockcopy fast search with 1x2 CTUs search range\n"
           "                                  - 2: Intrablockcopy Full search\n"
           "                                 Default %d\n", param->bEnableSCC);
#endif
#ifdef SVT_HEVC
        H0("   --[no]svt                     Enable SVT HEVC encoder %s\n", OPT(param->bEnableSvtHevc));
        H0("   --[no-]svt-hme                Enable Hierarchial motion estimation(HME) in SVT HEVC encoder \n");
        H0("   --svt-search-width            Motion estimation search area width for SVT HEVC encoder \n");
        H0("   --svt-search-height           Motion estimation search area height for SVT HEVC encoder \n");
        H0("   --[no-]svt-compressed-ten-bit-format  Enable 8+2 encoding mode for 10bit input in SVT HEVC encoder \n");
        H0("   --[no-]svt-speed-control      Enable speed control functionality to achieve real time encoding speed for  SVT HEVC encoder \n");
        H0("   --svt-preset-tuner            Enable additional faster presets of SVT; This only has to be used on top of x265's ultrafast preset. Accepts values in the range of 0-2 \n");
        H0("   --svt-hierarchical-level      Hierarchical layer for SVT-HEVC encoder; Accepts inputs in the range 0-3 \n");
        H0("   --svt-base-layer-switch-mode  Select whether B/P slice should be used in base layer for SVT-HEVC encoder\n"
           "                                  - 0: Use B-frames\n"
           "                                  - 1: Use P frames in the base layer \n");
        H0("   --svt-pred-struct             Select pred structure for SVT HEVC encoder;  Accepts inputs in the range 0-2 \n");
        H0("   --[no-]svt-fps-in-vps         Enable VPS timing info for SVT HEVC encoder  \n");
#endif
        H0(" ABR-ladder settings\n");
        H0("   --abr-ladder <file>           File containing config settings required for the generation of ABR-ladder\n");
        H1("\nExecutable return codes:\n");
        H1("    0 - encode successful\n");
        H1("    1 - unable to parse command line\n");
        H1("    2 - unable to open encoder\n");
        H1("    3 - unable to generate stream headers\n");
        H1("    4 - encoder abort\n");
        H0("\nSEI Message Options\n");
        H0("   --film-grain <filename>       File containing Film Grain Characteristics to be written as a SEI Message\n");
        H0("   --aom-film-grain <filename>   File containing Aom Film Grain Characteristics to be written as a SEI Message\n");
        H0("   --[no-]frame-rc              Enable configuring Rate Control parameters(QP, CRF or Bitrate) at frame level.Default 0\n"
           "                                Enable this option only when planning to invoke the API function x265_encoder_reconfig to configure Rate Control parameters\n");
#undef OPT
#undef H0
#undef H1
        if (level < X265_LOG_DEBUG)
            std::printf("\nUse --fullhelp for a full listing (or --log-level full --help)\n");
        std::printf("\n\nComplete documentation may be found at http://x265.readthedocs.org/en/default/cli.html\n");
    }

#if ENABLE_LIBVMAF
    static bool closeVmafInputFile(x265_param* param, FILE*& file, const char* description, const char* context)
    {
        if (!file)
            return false;

        bool closeFailed = std::ferror(file) != 0;
        if (std::fclose(file))
            closeFailed = true;
        if (closeFailed)
            x265_log(param, X265_LOG_WARNING, "Unable to close VMAF %s file %s\n", description, context);
        file = nullptr;
        return closeFailed;
    }
#endif

    bool CLIOptions::destroy()
    {
        bool closeFailed = false;
        if(argString && argString != orgArgv)
            std::free(argString);
        if (stringPool)
            std::free(stringPool);
        argString = nullptr;
        stringPool = nullptr;

        for (int i = 0; i < MAX_VIEWS; i++)
        {
            if (input[i])
                input[i]->release();
            input[i] = nullptr;
        }
        for (int i = 0; i < MAX_LAYERS; i++)
        {
            if (recon[i])
            {
                closeFailed |= !recon[i]->finalize();
                recon[i]->release();
            }
            recon[i] = nullptr;
        }
        if (qpfile)
        {
            bool fileCloseFailed = std::ferror(qpfile) != 0;
            if (std::fclose(qpfile))
                fileCloseFailed = true;
            closeFailed |= fileCloseFailed;
        }
        qpfile = nullptr;
        if (zoneFile)
        {
            bool fileCloseFailed = std::ferror(zoneFile) != 0;
            if (std::fclose(zoneFile))
                fileCloseFailed = true;
            closeFailed |= fileCloseFailed;
        }
        zoneFile = nullptr;
        if (dolbyVisionRpu)
        {
            bool fileCloseFailed = std::ferror(dolbyVisionRpu) != 0;
            if (std::fclose(dolbyVisionRpu))
                fileCloseFailed = true;
            closeFailed |= fileCloseFailed;
        }
        dolbyVisionRpu = nullptr;
        if (scenecutAwareQpConfig)
        {
            bool fileCloseFailed = std::ferror(scenecutAwareQpConfig) != 0;
            if (std::fclose(scenecutAwareQpConfig))
                fileCloseFailed = true;
            closeFailed |= fileCloseFailed;
        }
        scenecutAwareQpConfig = nullptr;
#if ENABLE_MULTIVIEW
        if (multiViewConfig)
        {
            bool fileCloseFailed = std::ferror(multiViewConfig) != 0;
            if (std::fclose(multiViewConfig))
                fileCloseFailed = true;
            closeFailed |= fileCloseFailed;
        }
        multiViewConfig = nullptr;
#endif
#if ENABLE_LIBVMAF
        if (vmafData)
        {
            closeFailed |= closeVmafInputFile(param, vmafData->reference_file, "reference", "during CLI cleanup");
            closeFailed |= closeVmafInputFile(param, vmafData->distorted_file, "distorted", "during CLI cleanup");
            x265_free(vmafData);
            vmafData = nullptr;
        }
#endif
        if (output)
        {
            output->closeFile(0, 0);
            closeFailed |= output->isFail();
            output->release();
        }
        output = nullptr;
        for (size_t i = 0; i < filters.size(); i++)
            filters[i]->release();
        filters.clear();
        if (closeFailed)
            x265_log(param, X265_LOG_WARNING, "CLI file handle cleanup reported a close failure\n");
        std::free(deferredLogFile);
        deferredLogFile = nullptr;
        if (param && api)
        {
            api->param_free(param);
            param = nullptr;
        }
        // Free dynamically allocated input filenames
        for (int i = 0; i < MAX_VIEWS; i++)
        {
            if (inputfn[i])
            {
                X265_FREE(inputfn[i]);
                inputfn[i] = nullptr;
            }
        }
        return closeFailed;
   }

    void CLIOptions::printStatus(uint32_t frameNum)
    {
        char buf[1024];
        int64_t time = x265_mdate();
        int64_t elapsed = time - startTime;

        if (!frameNum)
            return;

        bool updateConsole = bProgress && (!prevUpdateTime || time - prevUpdateTime >= UPDATE_INTERVAL);
        bool updateFile = param->pgfn && (!prevUpdateTimeFile || time - prevUpdateTimeFile >= UPDATE_INTERVAL_FILE);
        if (!updateConsole && !updateFile)
            return;

        double fps = elapsed > 0 ? frameNum * 1000000. / elapsed : 0;
        float bitrate = 0.008f * totalbytes * (param->fpsNum / param->fpsDenom) / ((float)frameNum);

        int eta = 0, eta_hh = 0, eta_mm = 0, eta_ss = 0, fps_prec, bitrate_prec, file_prec, estsz_prec = 0;
        double percentage = 0., estsz = 0., file_num, estsz_num = 0.;
        const char *file_unit, *estsz_unit = "";
        uint32_t progressFrames = (param->chunkEnd ? param->chunkEnd : param->totalFrames);
        fps_prec = fps > 999.5 ? 0 : fps > 99.5 ? 1 : fps > 9.95 ? 2 : 3;
        bitrate_prec = bitrate > 9999.5 ? 0 : bitrate > 999.5 ? 1 : 2;
        file_prec = totalbytes < 1048576000 ? 2 : totalbytes < 10485760000 ? 1 : 0;
        file_num = totalbytes < 1048576 ? (double)totalbytes / 1024. : (double)totalbytes / 1048576.;
        file_unit = totalbytes < 1048576 ? "K" : "M";
        if (expectedFrames)
        {
            const uint32_t remainingFrames = expectedFrames - X265_MIN(expectedFrames, frameNum);
            eta = (int)(elapsed * remainingFrames / ((int64_t)frameNum * 1000000));
            percentage = progressFrames ? 100. * frameNum / progressFrames : 0.;
            eta_hh = eta / 3600;
            eta_mm = (eta / 60) % 60;
            eta_ss = eta % 60;
            estsz = (double)totalbytes * expectedFrames / (frameNum * 1024.);
            estsz_prec = estsz < 1024000 ? 2 : estsz < 10240000 ? 1 : 0;
            estsz_num = estsz < 1024 ? estsz : estsz / 1024;
            estsz_unit = estsz < 1024 ? "K" : "M";
            std::snprintf(buf, sizeof(buf), "x265 [%.1f%%] %d/%d frames, %.*f fps, %.*f kb/s, %.*f %sB, eta %d:%02d:%02d, est.size %.*f %sB",
                percentage, frameNum, progressFrames, fps_prec, fps, bitrate_prec, bitrate,
                file_prec, file_num, file_unit,
                eta_hh, eta_mm, eta_ss,
                estsz_prec, estsz_num, estsz_unit);
        }
        else
            std::snprintf(buf, sizeof(buf), "x265 %d frames: %.*f fps, %.*f kb/s, %.*f %sB",
                frameNum, fps_prec, fps, bitrate_prec, bitrate,
                file_prec, file_num, file_unit);

        if (updateConsole)
        {
            if (param->bStylish && expectedFrames)
                std::fprintf(stderr, "\rx265 [%5.1f%%] %d/%d %.*f fps %.*f kb/s eta %d:%02d:%02d   ",
                    percentage, frameNum, progressFrames, fps_prec, fps, bitrate_prec, bitrate,
                    eta_hh, eta_mm, eta_ss);
            else
                std::fprintf(stderr, "%s       \r", buf + 5);
#if _WIN32
            if (GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_CHAR)
                SetConsoleTitle(buf);
#else
            SetConsoleTitle(buf);
#endif
            std::fflush(stderr);
            prevUpdateTime = time;
        }

        if (updateFile)
        {
            FILE *progressfp = x265_fopen(param->pgfn, "wb");
            if (progressfp)
            {
                bool wroteProgress = std::fprintf(progressfp,
                    "{\"frame\":%u,\"frames\":%u,\"fps\":%.*f,\"bitrate\":%.*f,\"size_bytes\":%.0f,\"progress\":%.4f,\"eta_seconds\":%d}\n",
                    frameNum, progressFrames, fps_prec, fps, bitrate_prec, bitrate,
                    (double)totalbytes, expectedFrames ? percentage / 100.0 : 0.0, expectedFrames ? eta : 0) >= 0;
                bool closeFailed = std::ferror(progressfp) != 0;
                if (std::fclose(progressfp))
                    closeFailed = true;
                if (closeFailed)
                    wroteProgress = false;
                if (wroteProgress)
                    prevUpdateTimeFile = time;
            }
            else
            {
                x265_log_file(param, X265_LOG_WARNING, "unable to open progress report file \"%s\"\n", param->pgfn);
                prevUpdateTimeFile = time;
            }
        }
    }

    bool CLIOptions::parseZoneParam(int argc, char **argv, x265_param* globalParam, int zonefileCount)
    {
        bool bError = false;
        x265_param* zoneParam = globalParam->rc.zones[zonefileCount].zoneParam;

        if (!prepareCliApiFromOptions(argc, argv, api))
        {
            x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", "output-depth", optarg);
            return true;
        }

        if (!zoneParam)
        {
            x265_log(nullptr, X265_LOG_ERROR, "param alloc failed\n");
            return true;
        }

#ifdef SVT_HEVC
        void* zoneSvtHevcParam = zoneParam->svtHevcParam;
#endif
        std::memcpy(zoneParam, globalParam, sizeof(x265_param));
#ifdef SVT_HEVC
        zoneParam->svtHevcParam = zoneSvtHevcParam;
#endif
        finalizeZoneParamCopy(zoneParam, globalParam);
#ifdef SVT_HEVC
        if (globalParam->svtHevcParam && !zoneParam->svtHevcParam)
            return true;
#endif

        if (zonefileCount == 0)
            globalParam->rc.zones[zonefileCount].keyframeMax = globalParam->keyframeMax;

        for (optind = 0;;)
        {
            int long_options_index = -1;
            int c = getopt_long(argc, argv, short_options, long_options, &long_options_index);
            if (c == -1)
                break;
            if (c == '?')
                return true;

            if (long_options_index < 0 && c > 0)
            {
                for (size_t i = 0; i < sizeof(long_options) / sizeof(long_options[0]); i++)
                {
                    if (long_options[i].val == c)
                    {
                        long_options_index = (int)i;
                        break;
                    }
                }

                if (long_options_index < 0)
                {
                    /* getopt_long might have already printed an error message */
                    if (c != 63)
                        x265_log(nullptr, X265_LOG_WARNING, "internal error: short option '%c' has no long option\n", c);
                    return true;
                }
            }
            if (long_options_index < 0)
            {
                x265_log(nullptr, X265_LOG_WARNING, "short option '%c' unrecognized\n", c);
                return true;
            }

            bError |= api->zone_param_parse(zoneParam, long_options[long_options_index].name, optarg) != 0;

            if (bError)
            {
                const char *name = long_options_index > 0 ? long_options[long_options_index].name : argv[optind - 2];
                x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", name, optarg);
                return true;
            }
        }

        if (optind < argc)
        {
            x265_log(nullptr, X265_LOG_ERROR, "extra unused zone file arguments given <%s>\n", argv[optind]);
            return true;
        }
        return false;
    }

    bool CLIOptions::parse(int argc, char **argv)
    {
        parseExitCode = -1;
        if (argc <= 1)
        {
            x265_log(nullptr, X265_LOG_ERROR, "No input file. Run x265 --help for a list of options.\n");
            return true;
        }

        bool bError = false;
        int bShowHelp = false;
        int inputBitDepth = 8;
        int outputBitDepth = 0;
        const char* explicitOutputDepthArg = nullptr;
        int reconFileBitDepth = 0;
        for (int view = 0; view < MAX_VIEWS; view++)
        {
            inputfn[view] = X265_MALLOC(char, sizeof(char) * 1024);
            if (!inputfn[view])
            {
                x265_log(nullptr, X265_LOG_ERROR, "Unable to allocate input filename buffer\n");
                return true;
            }
            std::fill_n(inputfn[view], 1024, char(0));
        }
        const char* reconfn[MAX_LAYERS] = { nullptr };
        const char *outputfn = nullptr;
        const char *preset = nullptr;
        const char *tune = nullptr;
        const char *profile = nullptr;
        int svtEnabled = 0;
        argCnt = argc;

        /* Presets are applied before all other options. */
        for (optind = 0;;)
        {
            int optionsIndex = -1;
            int c = getopt_long(argc, argv, short_options, long_options, &optionsIndex);
            if (c == -1)
                break;
            else if (c == 'p')
                preset = optarg;
            else if (c == 't')
                tune = optarg;
            else if (c == 'D')
            {
                int parsedOutputBitDepth = 0;
                bool bOutputBitDepthError = !parseCliIntOptarg(optarg, parsedOutputBitDepth) ||
                                            !isRecognizedOutputBitDepth(parsedOutputBitDepth);
                bError |= bOutputBitDepthError;
                if (!bOutputBitDepthError)
                    outputBitDepth = parsedOutputBitDepth;
                explicitOutputDepthArg = optarg;
            }
            else if (c == 'P')
                profile = optarg;
            else if (c == '?')
                bShowHelp = true;
            else if (!c && !std::strcmp(long_options[optionsIndex].name, "svt"))
                svtEnabled = 1;
        }

        if (bError)
        {
            x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", "output-depth",
                     explicitOutputDepthArg ? explicitOutputDepthArg : "(null)");
            return true;
        }

        if (!outputBitDepth && profile)
        {
            /* try to derive the output bit depth from the requested profile */
            if (std::strstr(profile, "10"))
                outputBitDepth = 10;
            else if (std::strstr(profile, "12"))
                outputBitDepth = 12;
            else
                outputBitDepth = 8;
        }

        api = x265_api_get(outputBitDepth);
        if (!api)
        {
            if (explicitOutputDepthArg)
            {
                x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", "output-depth",
                         explicitOutputDepthArg);
                return true;
            }
            x265_log(nullptr, X265_LOG_WARNING, "falling back to default bit-depth\n");
            api = x265_api_get(0);
        }

        param = api->param_alloc();
        if (!param)
        {
            x265_log(nullptr, X265_LOG_ERROR, "param alloc failed\n");
            return true;
        }
#if ENABLE_LIBVMAF
        vmafData = (x265_vmaf_data*)x265_malloc(sizeof(x265_vmaf_data));
        if (!vmafData)
        {
            x265_log(nullptr, X265_LOG_ERROR, "vmaf data alloc failed\n");
            return true;
        }
        *vmafData = x265_vmaf_data();
#endif

        if (api->param_default_preset(param, preset, tune) < 0)
        {
            x265_log(nullptr, X265_LOG_ERROR, "preset or tune unrecognized\n");
            return true;
        }

        if (bShowHelp)
        {
            printVersion(param, api);
            parseExitCode = 1;
            showHelp(param);
            return false;
        }

        //Set enable SVT-HEVC encoder first if found in the command line
        if (svtEnabled)
        {
            if (api->param_parse(param, "svt", nullptr))
                return true;
            if (preset && api->param_parse(param, "preset", preset))
                return true;
        }

        for (optind = 0;;)
        {
            int long_options_index = -1;
            int c = getopt_long(argc, argv, short_options, long_options, &long_options_index);
            if (c == -1)
                break;

            switch (c)
            {
            case 'h':
                printVersion(param, api);
                parseExitCode = 0;
                showHelp(param);
                return false;

            case 'V':
                printVersion(param, api);
                x265_report_simd(param);
                parseExitCode = 0;
                return false;

            default:
                if (long_options_index < 0 && c > 0)
                {
                    for (size_t i = 0; i < sizeof(long_options) / sizeof(long_options[0]); i++)
                    {
                        if (long_options[i].val == c)
                        {
                            long_options_index = (int)i;
                            break;
                        }
                    }

                    if (long_options_index < 0)
                    {
                        /* getopt_long might have already printed an error message */
                        if (c != 63)
                            x265_log(nullptr, X265_LOG_WARNING, "internal error: short option '%c' has no long option\n", c);
                        return true;
                    }
                }
                if (long_options_index < 0)
                {
                    x265_log(nullptr, X265_LOG_WARNING, "short option '%c' unrecognized\n", c);
                    return true;
                }
#define OPT(longname) \
                                            else if (!std::strcmp(long_options[long_options_index].name, longname))
#define OPT2(name1, name2) \
                                            else if (!std::strcmp(long_options[long_options_index].name, name1) || \
             !std::strcmp(long_options[long_options_index].name, name2))

                if (0);
                OPT("seek")
                {
                    int parsedSeek = 0;
                    if (!parseCliIntOptarg(optarg, parsedSeek))
                        bError = true;
                    else
                        this->seek = (uint32_t)parsedSeek;
                }
                OPT("frames")
                {
                    int parsedFramesToBeEncoded = 0;
                    if (!parseCliIntOptarg(optarg, parsedFramesToBeEncoded))
                        bError = true;
                    else
                        this->framesToBeEncoded = (uint32_t)parsedFramesToBeEncoded;
                }
                OPT("no-progress") this->bProgress = false;
                OPT("stylish") this->param->bStylish = true;
                OPT("output") outputfn = optarg;
                OPT("stats")
                {
                    const char* value = optarg;
                    const char* filename = *value == '=' ? value + 1 : value;
                    size_t length = std::strlen(filename);
#if _WIN32
                    std::u8string relative;
                    if (length >= sizeof(param->rc.statFileName))
                    {
                        relative = relativeStatsPath(filename);
                        if (!relative.empty())
                        {
                            length = relative.size();
                            // param_parse consumes one leading '=' before copying the filename.
                            if (relative.front() == u8'=')
                                relative.insert(relative.begin(), u8'=');
                            value = reinterpret_cast<const char*>(relative.c_str());
                        }
                    }
#endif
                    if (length >= sizeof(param->rc.statFileName))
                    {
                        x265_log(param, X265_LOG_ERROR, "--stats path exceeds %zu bytes; use a shorter relative path\n",
                                 sizeof(param->rc.statFileName) - 1);
                        return true;
                    }
                    bError |= api->param_parse(param, "stats", value) != 0;
                }
                OPT("log-file")
                {
                    bError |= api->param_parse(param, "log-file", optarg) != 0;
                    std::free(deferredLogFile);
                    deferredLogFile = param->logfn;
                    param->logfn = nullptr;
                }
                OPT("input")
                {
                    if (!copyCLIString(inputfn[0], 1024, optarg, "Input filename"))
                        return true;
                }
                OPT("recon") reconfn[0] = optarg;
                OPT("input-depth")
                {
                    int parsedInputBitDepth = 0;
                    if (!parseCliIntOptarg(optarg, parsedInputBitDepth))
                        bError = true;
                    else
                        inputBitDepth = (uint32_t)parsedInputBitDepth;
                }
                OPT("vf") this->vf = optarg;
                OPT("dither") this->bDither = true;
                OPT("recon-depth")
                {
                    int parsedReconFileBitDepth = 0;
                    if (!parseCliIntOptarg(optarg, parsedReconFileBitDepth))
                        bError = true;
                    else
                        reconFileBitDepth = (uint32_t)parsedReconFileBitDepth;
                }
                OPT("y4m") this->bForceY4m = true;
                OPT("profile") /* handled above */;
                OPT("preset")  /* handled above */;
                OPT("tune")    /* handled above */;
                OPT("output-depth")   /* handled above */;
                OPT("recon-y4m-exec") reconPlayCmd = optarg;
                OPT("svt")    /* handled above */;
                OPT("qpfile")
                {
                    this->qpfile = x265_fopen(optarg, "rb");
                    if (!this->qpfile)
                    {
                        x265_log_file(param, X265_LOG_ERROR, "%s qpfile not found or error in opening qp file\n", optarg);
                        return true;
                    }
                    else if (std::ferror(this->qpfile))
                    {
                        bool closeFailed = std::ferror(this->qpfile) != 0;
                        if (std::fclose(this->qpfile))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log(param, X265_LOG_WARNING, "Unable to close qpfile after open failure\n");
                        this->qpfile = nullptr;
                        x265_log_file(param, X265_LOG_ERROR, "%s qpfile not found or error in opening qp file\n", optarg);
                        return true;
                    }
                }
                OPT("pme")
                {
                    x265_log(param, X265_LOG_ERROR, " pme feature is deprecated from release 4.1 \n");
                    return true;
                }
                OPT("pmode")
                {
                    x265_log(param, X265_LOG_ERROR, " pmode feature is deprecated from release 4.1 \n");
                    return true;
                }
                OPT("dolby-vision-rpu")
                {
                    this->dolbyVisionRpu = x265_fopen(optarg, "rb");
                    if (!this->dolbyVisionRpu)
                    {
                        x265_log_file(param, X265_LOG_ERROR, "Dolby Vision RPU metadata file %s not found or error in opening file\n", optarg);
                        return true;
                    }
                    else if (std::ferror(this->dolbyVisionRpu))
                    {
                        bool closeFailed = std::ferror(this->dolbyVisionRpu) != 0;
                        if (std::fclose(this->dolbyVisionRpu))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log(param, X265_LOG_WARNING, "Unable to close Dolby Vision RPU metadata file after open failure\n");
                        this->dolbyVisionRpu = nullptr;
                        x265_log_file(param, X265_LOG_ERROR, "Dolby Vision RPU metadata file %s not found or error in opening file\n", optarg);
                        return true;
                    }
                }
                OPT("scenecut-qp-config")
                {
                    this->scenecutAwareQpConfig = x265_fopen(optarg, "rb");
                    if (!this->scenecutAwareQpConfig)
                    {
                        x265_log_file(param, X265_LOG_ERROR, "%s scenecut aware qp config file not found or error in opening config file\n", optarg);
                        return true;
                    }
                    else if (std::ferror(this->scenecutAwareQpConfig))
                    {
                        bool closeFailed = std::ferror(this->scenecutAwareQpConfig) != 0;
                        if (std::fclose(this->scenecutAwareQpConfig))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log(param, X265_LOG_WARNING, "Unable to close scenecut aware qp config file after open failure\n");
                        this->scenecutAwareQpConfig = nullptr;
                        x265_log_file(param, X265_LOG_ERROR, "%s scenecut aware qp config file not found or error in opening config file\n", optarg);
                        return true;
                    }
                }
#if ENABLE_MULTIVIEW
                OPT("multiview-config")
                {
                    this->multiViewConfig = x265_fopen(optarg, "rb");
                    if (!this->multiViewConfig)
                    {
                        x265_log_file(param, X265_LOG_ERROR, "%s Multiview config file not found or error in opening config file\n", optarg);
                        return true;
                    }
                    else if (std::ferror(this->multiViewConfig))
                    {
                        bool closeFailed = std::ferror(this->multiViewConfig) != 0;
                        if (std::fclose(this->multiViewConfig))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log(param, X265_LOG_WARNING, "Unable to close multiview config file after open failure\n");
                        this->multiViewConfig = nullptr;
                        x265_log_file(param, X265_LOG_ERROR, "%s Multiview config file not found or error in opening config file\n", optarg);
                        return true;
                    }
                }
#endif
                OPT("zonefile")
                {
                    this->zoneFile = x265_fopen(optarg, "rb");
                    if (!this->zoneFile)
                    {
                        x265_log_file(param, X265_LOG_ERROR, "%s zone file not found or error in opening zone file\n", optarg);
                        return true;
                    }
                    else if (std::ferror(this->zoneFile))
                    {
                        bool closeFailed = std::ferror(this->zoneFile) != 0;
                        if (std::fclose(this->zoneFile))
                            closeFailed = true;
                        if (closeFailed)
                            x265_log(param, X265_LOG_WARNING, "Unable to close zone file after open failure\n");
                        this->zoneFile = nullptr;
                        x265_log_file(param, X265_LOG_ERROR, "%s zone file not found or error in opening zone file\n", optarg);
                        return true;
                    }
                }
                OPT("no-zonefile-rc-init") this->param->bNoResetZoneConfig = true;
                OPT("fullhelp")
                {
                    param->logLevel = X265_LOG_FULL;
                    printVersion(param, api);
                    parseExitCode = 0;
                    showHelp(param);
                    return false;
                }
                else
                    bError |= api->param_parse(param, long_options[long_options_index].name, optarg) != 0;
                if (bError)
                {
                    const char *name = long_options_index > 0 ? long_options[long_options_index].name : argv[optind - 2];
                    x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", name, optarg);
                    return true;
                }
#undef OPT
            }
        }

#if !ENABLE_MULTIVIEW
            if (optind < argc && !(*inputfn[0]))
            {
                if (!copyCLIString(inputfn[0], 1024, argv[optind++], "Input filename"))
                    return true;
            }
#else
        if (!this->multiViewConfig)
        {
            if (optind < argc && !(*inputfn[0]))
            {
                if (!copyCLIString(inputfn[0], 1024, argv[optind++], "Input filename"))
                    return true;
            }
        }
#endif
        if (optind < argc && !outputfn)
            outputfn = argv[optind++];
        if (optind < argc)
        {
            x265_log(param, X265_LOG_WARNING, "extra unused command arguments given <%s>\n", argv[optind]);
            return true;
        }

        if (this->vf)
        {
            bool bFail = Filter::parseFilterString(this->vf, &this->filters);
            if (bFail)
                return true;
        }

#if ENABLE_MULTIVIEW
        if (this->multiViewConfig)
        {
            if (!this->parseMultiViewConfig(inputfn))
            {
                x265_log(nullptr, X265_LOG_ERROR, "Unable to parse multiview config file \n");
                bool closeFailed = std::ferror(this->multiViewConfig) != 0;
                if (std::fclose(this->multiViewConfig))
                    closeFailed = true;
                if (closeFailed)
                    x265_log(param, X265_LOG_WARNING, "Unable to close multiview config file after parse failure\n");
                this->multiViewConfig = nullptr;
                return true;
            }
        }
#endif
        int derivedNumLayers = 0;
        if (!validateViewLayerLimits(param, derivedNumLayers))
            return true;
        param->numLayers = derivedNumLayers;
        if (!outputfn)
        {
            x265_log(param, X265_LOG_ERROR, "input or output file not specified, try --help for help\n");
            for (int view = 0; view < param->numViews; view++)
            {
                if (!inputfn[view])
                {
                    x265_log(param, X265_LOG_ERROR, "input or output file not specified, try --help for help\n");
                    return true;
                }
            }
            return true;
        }

        if (param->internalBitDepth != api->bit_depth)
        {
            x265_log(param, X265_LOG_ERROR, "Only bit depths of %d are supported in this build\n", api->bit_depth);
            return true;
        }

#ifdef SVT_HEVC
        if (svtEnabled)
        {
            EB_H265_ENC_CONFIGURATION* svtParam = (EB_H265_ENC_CONFIGURATION*)param->svtHevcParam;
            if (!svtParam)
            {
                x265_log(param, X265_LOG_ERROR, "SVT-HEVC encoder: Missing parameter storage\n");
                return true;
            }
            param->sourceWidth = svtParam->sourceWidth;
            param->sourceHeight = svtParam->sourceHeight;
            param->fpsNum = svtParam->frameRateNumerator;
            param->fpsDenom = svtParam->frameRateDenominator;
            svtParam->encoderBitDepth = inputBitDepth;
        }
#endif
        InputFileInfo info[MAX_VIEWS];
        const int viewCount = param->format != 0 ? 1 : param->numViews;
        for (int i = 0; i < viewCount; i++)
        {
            info[i].filename = inputfn[i];
            info[i].isCancelled = AbrEncoder::isInterrupted;
            info[i].depth = inputBitDepth;
            info[i].csp = param->internalCsp;
            info[i].width = param->sourceWidth;
            info[i].height = param->sourceHeight;
            info[i].fpsNum = param->fpsNum;
            info[i].fpsDenom = param->fpsDenom;
            info[i].sarWidth = param->vui.sarWidth;
            info[i].sarHeight = param->vui.sarHeight;
            info[i].skipFrames = seek;
            info[i].encodeToFrame = this->framesToBeEncoded;
            info[i].frameCount = 0;
            getParamAspectRatio(param, info[i].sarWidth, info[i].sarHeight);

            this->input[i] = InputFile::open(info[i], this->bForceY4m, param->numScalableLayers > 1, param->format);
            if (!this->input[i] || this->input[i]->isFail() || AbrEncoder::isInterrupted())
            {
                x265_log_file(param, X265_LOG_ERROR, "unable to open input file <%s>\n", inputfn[i]);
                for (int releaseIdx = 0; releaseIdx <= i; releaseIdx++)
                {
                    if (this->input[releaseIdx])
                    {
                        this->input[releaseIdx]->release();
                        this->input[releaseIdx] = nullptr;
                    }
                }
                return true;
            }

            if (info[i].depth < 8 || info[i].depth > 16)
            {
                x265_log(param, X265_LOG_ERROR, "Input bit depth (%d) must be between 8 and 16\n", inputBitDepth);
                for (int releaseIdx = 0; releaseIdx <= i; releaseIdx++)
                {
                    if (this->input[releaseIdx])
                    {
                        this->input[releaseIdx]->release();
                        this->input[releaseIdx] = nullptr;
                    }
                }
                return true;
            }
        }

        if (viewCount > 1)
        {
            for (int i = 1; i < viewCount; i++)
            {
                if (info[i].width != info[0].width || info[i].height != info[0].height ||
                    info[i].csp != info[0].csp || info[i].depth != info[0].depth ||
                    info[i].fpsNum != info[0].fpsNum || info[i].fpsDenom != info[0].fpsDenom ||
                    info[i].sarWidth != info[0].sarWidth || info[i].sarHeight != info[0].sarHeight)
                {
                    x265_log(param, X265_LOG_ERROR, "Multiview input file <%s> does not match the first view\n", inputfn[i]);
                    for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                    {
                        if (this->input[releaseIdx])
                        {
                            this->input[releaseIdx]->release();
                            this->input[releaseIdx] = nullptr;
                        }
                    }
                    return true;
                }
            }
        }

        /* Unconditionally accept height/width/csp/bitDepth from file info */
        param->sourceWidth = info[0].width;
        param->sourceHeight = info[0].height;
        param->internalCsp = info[0].csp;
        param->sourceBitDepth = info[0].depth;

        /* Accept fps and sar from file info if not specified by user */
        if (param->fpsDenom == 0 || param->fpsNum == 0)
        {
            param->fpsDenom = info[0].fpsDenom;
            param->fpsNum = info[0].fpsNum;
        }
        if (!param->vui.aspectRatioIdc && info[0].sarWidth && info[0].sarHeight)
            setParamAspectRatio(param, info[0].sarWidth, info[0].sarHeight);
        expectedFrames = framesToBeEncoded;
        if (!expectedFrames && info[0].frameCount > (int)seek)
        {
            expectedFrames = info[0].frameCount - seek;
            // Raw input must read to EOF to detect a partial frame after the estimated count.
            if (!info[0].frameCountIsEstimate)
                framesToBeEncoded = expectedFrames;
        }
        param->totalFrames = expectedFrames;

#ifdef SVT_HEVC
        if (svtEnabled)
        {
            EB_H265_ENC_CONFIGURATION* svtParam = (EB_H265_ENC_CONFIGURATION*)param->svtHevcParam;
            if (!svtParam)
            {
                x265_log(param, X265_LOG_ERROR, "SVT-HEVC encoder: Missing parameter storage\n");
                return true;
            }
            svtParam->sourceWidth = param->sourceWidth;
            svtParam->sourceHeight = param->sourceHeight;
            svtParam->frameRateNumerator = param->fpsNum;
            svtParam->frameRateDenominator = param->fpsDenom;
            svtParam->framesToBeEncoded = param->totalFrames;
            svtParam->encoderColorFormat = (EB_COLOR_FORMAT)param->internalCsp;
        }
#endif

        /* Force CFR until we have support for VFR */
        info[0].timebaseNum = param->fpsDenom;
        info[0].timebaseDenom = param->fpsNum;

        if (param->bField && param->interlaceMode)
        {   // Field FPS
            param->fpsNum *= 2;
            // Field height
            param->sourceHeight = param->sourceHeight >> 1;
            // Number of fields to encode
            param->totalFrames *= 2;
        }

        if (api->param_apply_profile(param, profile))
        {
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            return true;
        }

        if (param->logLevel >= X265_LOG_INFO || (param->logfn && param->logfLevel >= X265_LOG_INFO))
        {
            char buf[128];
            int p = std::snprintf(buf, sizeof(buf), "%dx%d fps %d/%d %sp%d", param->sourceWidth, param->sourceHeight,
                param->fpsNum, param->fpsDenom, x265_source_csp_names[param->internalCsp], info[0].depth);

            int width, height;
            getParamAspectRatio(param, width, height);
            if (width && height)
                p += std::snprintf(buf + p, sizeof(buf) - p, " sar %d:%d", width, height);

            if (!expectedFrames || info[0].frameCount <= 0)
                std::snprintf(buf + p, sizeof(buf) - p, " unknown frame count");
            else
                std::snprintf(buf + p, sizeof(buf) - p, " frames %u - %u of %d", seek, seek + expectedFrames - 1, info[0].frameCount);

            for (int view = 0; view < viewCount; view++)
                general_log(param, input[view]->getName(), X265_LOG_INFO, "%s\n", buf);
        }

        for (int view = 0; view < viewCount; view++)
        {
            this->input[view]->startReader();
            if (this->input[view]->isFail())
            {
                x265_log_file(param, X265_LOG_ERROR, "unable to start input reader for <%s>\n", inputfn[view]);
                for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                {
                    if (this->input[releaseIdx])
                    {
                        this->input[releaseIdx]->release();
                        this->input[releaseIdx] = nullptr;
                    }
                }
                return true;
            }
        }

        if (reconfn[0])
        {
            if (isAbrLadderConfig && !*reconfn[0])
            {
                x265_log(param, X265_LOG_ERROR, "ABR recon filename must not be empty\n");
                return true;
            }
            if (reconFileBitDepth == 0)
                reconFileBitDepth = param->internalBitDepth;
            std::vector<std::string> derivedReconNames;
#if ENABLE_ALPHA || ENABLE_MULTIVIEW
            if (param->bEnableAlpha || param->numViews > 1)
            {
                std::string temp = reconfn[0];
                const size_t separator = temp.find_last_of("/\\");
                const size_t basename = separator == std::string::npos ? 0 : separator + 1;
                size_t extensionPos = temp.find_last_of('.');
                if (extensionPos != std::string::npos && extensionPos < basename)
                    extensionPos = std::string::npos;
                if (extensionPos == basename)
                {
                    x265_log(param, X265_LOG_ERROR, "recon file name must include a non-empty base name for alpha or multiview output\n");
                    for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                    {
                        if (this->input[releaseIdx])
                        {
                            this->input[releaseIdx]->release();
                            this->input[releaseIdx] = nullptr;
                        }
                    }
                    return true;
                }
                if (extensionPos != std::string::npos)
                    temp.erase(extensionPos);
                if (temp.empty())
                {
                    x265_log(param, X265_LOG_ERROR, "recon file name must include a non-empty base name for alpha or multiview output\n");
                    for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                    {
                        if (this->input[releaseIdx])
                        {
                            this->input[releaseIdx]->release();
                            this->input[releaseIdx] = nullptr;
                        }
                    }
                    return true;
                }
                derivedReconNames.reserve(param->numLayers);
                for (int view = 0; view < param->numLayers; view++)
                {
                    derivedReconNames.push_back(temp + "-" + std::to_string(view) + ".yuv");
                    reconfn[view] = derivedReconNames.back().c_str();
                }
            }
#endif
            for (int i = 0; i < param->numLayers; i++)
                reconFileNames[i] = reconfn[i];
        }
        outputInfo = info[0];
        outputFileName = outputfn;
        reconBitDepth = reconFileBitDepth;
        return false;
    }

    bool CLIOptions::checkAuxiliaryOutputs(const OutputStaging& staging) const
    {
        for (const char* name : inputfn)
        {
            if (!name || !*name || !std::strcmp(name, "-"))
                continue;
#if _WIN32
            // An opened pipe can report ERROR_PIPE_BUSY to a disk path query.
            if (!_strnicmp(name, R"(\\.\pipe\)", 9) || !_strnicmp(name, R"(\\?\pipe\)", 9))
                continue;
#endif
            if (!staging.checkAuxiliary(name))
                return false;
        }
        if (!staging.checkAuxiliary(deferredLogFile) || !staging.checkAuxiliary(param->logfn) || !staging.checkAuxiliary(param->csvfn) ||
            !staging.checkAuxiliary(param->pgfn))
            return false;
        const auto checkStats = [&staging](const char* name) {
            return staging.checkAuxiliary(name) &&
                staging.checkAuxiliary((std::string(name) + ".temp").c_str());
        };
        if (param->rc.bStatWrite)
        {
            const char* name = *param->rc.statFileName ? param->rc.statFileName : "x265_2pass.log";
            if (stagedStats[0].empty() && !staging.checkAuxiliary(name))
                return false;
            if (param->rc.cuTree && (!param->rc.bStatRead || param->analysisMultiPassRefine) &&
                stagedStats[1].empty() && !staging.checkAuxiliary((std::string(name) + ".cutree").c_str()))
                return false;
            if (param->analysisMultiPassRefine || param->analysisMultiPassDistortion)
            {
                name = *param->analysisReuseFileName ? param->analysisReuseFileName : "x265_analysis.dat";
                if (!checkStats(name))
                    return false;
            }
        }
        // Multi-encode ladders exchange analysis in memory.
        if (*param->analysisSave && param->bUseAnalysisFile && !checkStats(param->analysisSave))
            return false;
        return true;
    }

    bool CLIOptions::prepareStats()
    {
        if (!param->rc.bStatWrite)
            return true;
        const char* name = *param->rc.statFileName ? param->rc.statFileName : "x265_2pass.log";
        if (!statsStaging || !statsStaging->prepare(name, stagedStats[0]))
            return false;
        // configure() can disable CU-tree, so its companion is optional at publication.
        if (param->rc.cuTree && !param->rc.bStatRead &&
            !statsStaging->prepare((std::string(name) + ".cutree").c_str(), stagedStats[1], false, true))
            return false;
        return true;
    }

    bool CLIOptions::protectStatsInputs()
    {
        if (!param->rc.bStatRead)
            return true;
        const char* name = *param->rc.statFileName ? param->rc.statFileName : "x265_2pass.log";
        if (!param->rc.bStatWrite && !statsStaging->protectInput(name))
            return false;
        return !param->rc.cuTree || statsStaging->protectInput((std::string(name) + ".cutree").c_str());
    }

    bool CLIOptions::openOutputs(OutputStaging* staging)
    {
        InputFileInfo info[MAX_VIEWS] = {};
        info[0] = outputInfo;
        const int viewCount = param->format != 0 ? 1 : param->numViews;
        const int reconFileBitDepth = reconBitDepth;
        std::string stagedOutput;
        std::string stagedRecon[MAX_LAYERS];
        const char* outputfn = outputFileName.c_str();
        const char* reconfn[MAX_LAYERS] = { nullptr };
        if (staging && !staging->prepare(outputfn, stagedOutput, true))
            return true;
        if (staging)
            outputfn = stagedOutput.c_str();
        for (int i = 0; i < param->numLayers; i++)
        {
            if (reconFileNames[i].empty())
                continue;
            reconfn[i] = reconFileNames[i].c_str();
            if (staging)
            {
                if (!staging->prepare(reconfn[i], stagedRecon[i]))
                    return true;
                reconfn[i] = stagedRecon[i].c_str();
            }
        }
        if (reconfn[0])
        {
            for (int i = 0; i < param->numLayers; i++)
            {
                this->recon[i] = ReconFile::open(reconfn[i], param->sourceWidth, param->sourceHeight, reconFileBitDepth,
                    param->fpsNum, param->fpsDenom, param->internalCsp, param->sourceBitDepth);
                if (!this->recon[i] || this->recon[i]->isFail())
                {
                    x265_log(param, X265_LOG_WARNING, "unable to write reconstructed outputs file\n");
                    if (this->recon[i])
                    {
                        this->recon[i]->release();
                        this->recon[i] = 0;
                    }
                    if (staging)
                        return true;
                }
                else
                    general_log(param, this->recon[i]->getName(), X265_LOG_INFO,
                        "reconstructed images %dx%d fps %d/%d %s\n",
                        param->sourceWidth, param->sourceHeight, param->fpsNum, param->fpsDenom,
                        x265_source_csp_names[param->internalCsp]);
            }
        }
#if ENABLE_LIBVMAF
        if (!reconfn[0])
        {
            x265_log(param, X265_LOG_ERROR, "recon file must be specified to get VMAF score, try --help for help\n");
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            return true;
        }
        if (!this->recon[0])
        {
            x265_log(param, X265_LOG_ERROR, "recon file must be writable to get VMAF score\n");
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
            {
                if (this->recon[releaseIdx])
                {
                    this->recon[releaseIdx]->release();
                    this->recon[releaseIdx] = nullptr;
                }
            }
            return true;
        }
        const char *str = std::strrchr(info[0].filename, '.');

        if (str && !std::strcmp(str, ".y4m"))
        {
            x265_log(param, X265_LOG_ERROR, "VMAF supports YUV file format only.\n");
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
            {
                if (this->recon[releaseIdx])
                {
                    this->recon[releaseIdx]->release();
                    this->recon[releaseIdx] = nullptr;
                }
            }
            return true;
        }
        if (param->internalCsp == X265_CSP_I420 || param->internalCsp == X265_CSP_I422 || param->internalCsp == X265_CSP_I444)
        {
            vmafData->reference_file = x265_fopen(inputfn[0], "rb");
            vmafData->distorted_file = x265_fopen(reconfn[0], "rb");
            if (!vmafData->reference_file || !vmafData->distorted_file)
            {
                x265_log(param, X265_LOG_ERROR, "unable to open VMAF input files\n");
                closeVmafInputFile(param, vmafData->reference_file, "reference", "after open failure");
                closeVmafInputFile(param, vmafData->distorted_file, "distorted", "after open failure");
                for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                {
                    if (this->input[releaseIdx])
                    {
                        this->input[releaseIdx]->release();
                        this->input[releaseIdx] = nullptr;
                    }
                }
                for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
                {
                    if (this->recon[releaseIdx])
                    {
                        this->recon[releaseIdx]->release();
                        this->recon[releaseIdx] = nullptr;
                    }
                }
                return true;
            }
            if (!vmafData->reference_file || !vmafData->distorted_file ||
                ferror(vmafData->reference_file) || ferror(vmafData->distorted_file))
            {
                x265_log(param, X265_LOG_ERROR, "unable to open VMAF input files\n");
                closeVmafInputFile(param, vmafData->reference_file, "reference", "after open failure");
                closeVmafInputFile(param, vmafData->distorted_file, "distorted", "after open failure");
                for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
                {
                    if (this->input[releaseIdx])
                    {
                        this->input[releaseIdx]->release();
                        this->input[releaseIdx] = nullptr;
                    }
                }
                for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
                {
                    if (this->recon[releaseIdx])
                    {
                        this->recon[releaseIdx]->release();
                        this->recon[releaseIdx] = nullptr;
                    }
                }
                return true;
            }
        }
        else
        {
            x265_log(param, X265_LOG_ERROR, "VMAF will support only yuv420p, yu422p, yu444p, yuv420p10le, yuv422p10le, yuv444p10le formats.\n");
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
            {
                if (this->recon[releaseIdx])
                {
                    this->recon[releaseIdx]->release();
                    this->recon[releaseIdx] = nullptr;
                }
            }
            return true;
        }
#endif
        this->output = OutputFile::open(outputfn, info[0]);
        if (!this->output || this->output->isFail())
        {
            x265_log_file(param, X265_LOG_ERROR, "failed to open output file <%s> for writing\n", outputfn);
            if (this->output)
            {
                this->output->release();
                this->output = nullptr;
            }
#if ENABLE_LIBVMAF
            closeVmafInputFile(param, vmafData->reference_file, "reference", "after output open failure");
            closeVmafInputFile(param, vmafData->distorted_file, "distorted", "after output open failure");
#endif
            for (int releaseIdx = 0; releaseIdx < viewCount; releaseIdx++)
            {
                if (this->input[releaseIdx])
                {
                    this->input[releaseIdx]->release();
                    this->input[releaseIdx] = nullptr;
                }
            }
            for (int releaseIdx = 0; releaseIdx < param->numLayers; releaseIdx++)
            {
                if (this->recon[releaseIdx])
                {
                    this->recon[releaseIdx]->release();
                    this->recon[releaseIdx] = nullptr;
                }
            }
            return true;
        }
        general_log_file(param, this->output->getName(), X265_LOG_INFO, "output file: %s\n", outputFileName.c_str());

        return false;
    }

    bool CLIOptions::parseQPFile(x265_picture &pic_org)
    {
        int32_t num = -1, qp;
        char type;
        long filePos;
        char line[CONFIG_LINE_BUFFER_SIZE];
        pic_org.forceqp = 0;
        pic_org.sliceType = X265_TYPE_AUTO;
        while (num < pic_org.poc)
        {
            filePos = std::ftell(qpfile);
            if (filePos < 0)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Unable to query qpfile position before parsing frame %d\n", pic_org.poc);
                return false;
            }
            qp = -1;
            if (!std::fgets(line, sizeof(line), qpfile))
            {
                if (std::ferror(qpfile))
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Unable to read qpfile while parsing frame %d\n", pic_org.poc);
                    return false;
                }
                break;
            }
            if (!validateConfigFileLine(qpfile, "QP file", 0, line, sizeof(line)))
                return false;

            int index = (int)std::strcspn(line, "\r\n");
            line[index] = '\0';

            if (isQpFileSkippableLine(line))
                continue;

            bool hasValidLine = parseQpFileLine(line, num, type, qp);

            if (num > pic_org.poc || !hasValidLine)
            {
                if (std::fseek(qpfile, filePos, SEEK_SET))
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Unable to restore qpfile position for frame %d\n", pic_org.poc);
                    return false;
                }
                break;
            }
            if (num < pic_org.poc)
                continue;
            int nextForceQp = 0;
            int nextSliceType = X265_TYPE_AUTO;
            if (qp >= 0)
                nextForceQp = qp + 1;
            if (type == 'I') nextSliceType = X265_TYPE_IDR;
            else if (type == 'i') nextSliceType = X265_TYPE_I;
            else if (type == 'K') nextSliceType = param->bOpenGOP ? X265_TYPE_I : X265_TYPE_IDR;
            else if (type == 'P') nextSliceType = X265_TYPE_P;
            else if (type == 'B') nextSliceType = X265_TYPE_BREF;
            else if (type == 'b') nextSliceType = X265_TYPE_B;
            else
                return false;
            if (qp < -1 || qp > QP_MAX_MAX)
                return false;
            pic_org.forceqp = nextForceQp;
            pic_org.sliceType = nextSliceType;
        }
        return true;
    }

    bool CLIOptions::parseZoneFile()
    {
        char line[CONFIG_LINE_BUFFER_SIZE];
        char* argLine;
        int zonefileCount = 0;
        int lineNumber = 0;

        while (std::fgets(line, sizeof(line), zoneFile))
        {
            lineNumber++;
            if (!validateConfigFileLine(zoneFile, "Zone file", lineNumber, line, sizeof(line)))
                return false;
            char* entry = line;
            while (std::isspace((unsigned char)*entry)) entry++;
            if (!((*entry == '#') || (*entry == '\0') || (std::strcmp(entry, "\r\n") == 0) || (std::strcmp(entry, "\n") == 0)))
                zonefileCount++;
        }

        if (!rewindConfigFile(zoneFile, "Zone file"))
            return false;
        if (!zonefileCount)
        {
            x265_log(nullptr, X265_LOG_ERROR, "Zone file contains no valid entries\n");
            return false;
        }

        char **args = (char**)alloca(256 * sizeof(char *));
        x265_param stagedParam = *param;
        stagedParam.rc.zonefileCount = zonefileCount;
        stagedParam.rc.zones = x265_zone_alloc(zonefileCount, 1);
        if (!stagedParam.rc.zones)
        {
            x265_log(nullptr, X265_LOG_ERROR, "Unable to allocate zone file entries\n");
            return false;
        }
        if (!rewindConfigFile(zoneFile, "Zone file"))
        {
            x265_zone_free(&stagedParam);
            return false;
        }
        lineNumber = 0;
        bool bParseError = false;
        for (int i = 0; i < zonefileCount; i++)
        {
            stagedParam.rc.zones[i].startFrame = -1;
            while (std::fgets(line, sizeof(line), zoneFile))
            {
                lineNumber++;
                if (!validateConfigFileLine(zoneFile, "Zone file", lineNumber, line, sizeof(line)))
                {
                    bParseError = true;
                    break;
                }
                char* entry = line;
                while (std::isspace((unsigned char)*entry)) entry++;
                if (*entry == '#' || *entry == '\0' || (std::strcmp(entry, "\r\n") == 0) || (std::strcmp(entry, "\n") == 0))
                    continue;
                int index = (int)std::strcspn(line, "\r\n");
                line[index] = '\0';
                argLine = line;
                while (std::isspace((unsigned char)*argLine)) argLine++;
                char* start = argLine;
                while (*start && !std::isspace((unsigned char)*start))
                    start++;
                if (!*start)
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Missing zone file arguments at line %d\n", lineNumber);
                    bParseError = true;
                    break;
                }
                *start++ = '\0';
                int32_t startFrame = 0;
                if (!parseCliInt32Token(argLine, startFrame))
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Invalid zone file start frame at line %d\n", lineNumber);
                    bParseError = true;
                    break;
                }
                stagedParam.rc.zones[i].startFrame = startFrame;
                while (std::isspace((unsigned char)*start)) start++;
                if (!*start)
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Missing zone file arguments at line %d\n", lineNumber);
                    bParseError = true;
                    break;
                }
                int argCount = 0;
                if (!prepareConfigSubparseArgs(start, args, 256, argCount, "Zone file entry", lineNumber))
                {
                    bParseError = true;
                    break;
                }
                CLIOptions cliopt;
                if (cliopt.parseZoneParam(argCount, args, &stagedParam, i))
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Invalid zone file arguments at line %d\n", lineNumber);
                    cliopt.destroy();
                    bParseError = true;
                    break;
                }
                break;
            }
            if (bParseError)
                break;
        }
        if (bParseError)
        {
            x265_zone_free(&stagedParam);
            return false;
        }
        param->rc.zonefileCount = zonefileCount;
        param->rc.zones = stagedParam.rc.zones;
        stagedParam.rc.zones = nullptr;
        stagedParam.rc.zonefileCount = 0;
        return true;
    }

    /* Parse the RPU file and extract the RPU corresponding to the current picture
    * and fill the rpu field of the input picture */
    int CLIOptions::rpuParser(x265_picture * pic)
    {
        if (!pic || !pic->rpu.payload)
        {
            x265_log(nullptr, X265_LOG_ERROR, "Dolby Vision RPU parser requires a preallocated payload buffer\n");
            return 1;
        }

        uint8_t byteVal;
        uint8_t stagedPayload[1024];
        uint32_t code = 0;
        int bytesRead = 0;
        int stagedPayloadSize = 0;
        pic->rpu.payloadSize = 0;

        if (!pic->pts)
        {
            while (bytesRead++ < 4 && fread(&byteVal, sizeof(uint8_t), 1, dolbyVisionRpu))
                code = (code << 8) | byteVal;

            if (ferror(dolbyVisionRpu))
            {
                x265_log(nullptr, X265_LOG_ERROR, "Unable to read Dolby Vision RPU data for POC %d\n", pic->pts);
                return 1;
            }
            if (code != START_CODE)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Invalid Dolby Vision RPU startcode in POC %d\n", pic->pts);
                return 1;
            }
        }

        bytesRead = 0;
        while (fread(&byteVal, sizeof(uint8_t), 1, dolbyVisionRpu))
        {
            code = (code << 8) | byteVal;
            if (bytesRead++ < 3)
                continue;
            if (bytesRead >= 1024)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Invalid Dolby Vision RPU size in POC %d\n", pic->pts);
                return 1;
            }

            if (code != START_CODE)
                stagedPayload[stagedPayloadSize++] = (code >> (3 * 8)) & 0xFF;
            else
            {
                if (!stagedPayloadSize)
                {
                    x265_log(nullptr, X265_LOG_ERROR, "Invalid Dolby Vision RPU size in POC %d\n", pic->pts);
                    return 1;
                }
                std::memcpy(pic->rpu.payload, stagedPayload, stagedPayloadSize);
                pic->rpu.payloadSize = stagedPayloadSize;
                return 0;
            }
        }

        if (ferror(dolbyVisionRpu))
        {
            x265_log(nullptr, X265_LOG_ERROR, "Unable to read Dolby Vision RPU data for POC %d\n", pic->pts);
            return 1;
        }
        int bytesLeft = bytesRead - stagedPayloadSize;
        if (!bytesLeft && !stagedPayloadSize)
        {
            if (!pic->pts && code == START_CODE)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Invalid Dolby Vision RPU size in POC %d\n", pic->pts);
                return 1;
            }
            x265_log(nullptr, X265_LOG_WARNING, "Dolby Vision RPU not found for POC %d\n", pic->pts);
            return 0;
        }
        int ShiftBytes = START_CODE_BYTES - bytesLeft;
        if (stagedPayloadSize + bytesLeft > (int)sizeof(stagedPayload))
        {
            x265_log(nullptr, X265_LOG_ERROR, "Invalid Dolby Vision RPU size in POC %d\n", pic->pts);
            return 1;
        }
        code = (code << ShiftBytes * 8);
        for (int i = 0; i < bytesLeft; i++)
        {
            stagedPayload[stagedPayloadSize++] = (code >> (3 * 8)) & 0xFF;
            code = (code << 8);
        }
        std::memcpy(pic->rpu.payload, stagedPayload, stagedPayloadSize);
        pic->rpu.payloadSize = stagedPayloadSize;
        return 0;
    }

    bool CLIOptions::parseScenecutAwareQpConfig()
    {
        char line[CONFIG_LINE_BUFFER_SIZE];
        char* argLine;
        x265_param stagedParam = *param;
        int lineNumber = 0;
        bool foundConfig = false;
        if (!rewindConfigFile(scenecutAwareQpConfig, "Scenecut-aware QP config"))
            return false;
        while (std::fgets(line, sizeof(line), scenecutAwareQpConfig))
        {
            lineNumber++;
            if (!validateConfigFileLine(scenecutAwareQpConfig, "Scenecut-aware QP config", lineNumber, line, sizeof(line)))
                return false;
            char* entry = line;
            while (std::isspace((unsigned char)*entry)) entry++;
            if (*entry == '#' || *entry == '\0' || (std::strcmp(entry, "\r\n") == 0) || (std::strcmp(entry, "\n") == 0))
                continue;
            if (foundConfig)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Scenecut-aware QP config supports only one entry (extra entry at line %d)\n", lineNumber);
                return false;
            }
            int index = (int)std::strcspn(line, "\r\n");
            line[index] = '\0';
            argLine = line;
            while (std::isspace((unsigned char)*argLine)) argLine++;
            char* start = std::strchr(argLine, '-');
            if (!start)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Missing scenecut-aware QP config arguments at line %d\n", lineNumber);
                return false;
            }
            foundConfig = true;
            char **args = (char**)std::malloc(256 * sizeof(char *));
            if (!args)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Unable to allocate scenecut-aware QP config arguments\n");
                return false;
            }
            int argCount = 0;
            if (!prepareConfigSubparseArgs(start, args, 256, argCount, "Scenecut-aware QP config", lineNumber))
            {
                std::free(args);
                return false;
            }
            CLIOptions cliopt;
            if (cliopt.parseScenecutAwareQpParam(argCount, args, &stagedParam))
            {
                std::free(args);
                cliopt.destroy();
                x265_log(nullptr, X265_LOG_ERROR, "Invalid scenecut-aware QP config arguments at line %d\n", lineNumber);
                return false;
            }
            std::free(args);
        }
        if (!foundConfig)
        {
            x265_log(nullptr, X265_LOG_ERROR, "Scenecut-aware QP config contains no valid entries\n");
            return false;
        }
        *param = stagedParam;
        return true;
    }
    bool CLIOptions::parseScenecutAwareQpParam(int argc, char **argv, x265_param* globalParam)
    {
        bool bError = false;
        if (!prepareCliApiFromOptions(argc, argv, api))
        {
            x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", "output-depth", optarg);
            return true;
        }
        for (optind = 0;;)
        {
            int long_options_index = -1;
            int c = getopt_long(argc, argv, short_options, long_options, &long_options_index);
            if (c == -1)
                break;
            if (c == '?')
                return true;
            if (long_options_index < 0 && c > 0)
            {
                for (size_t i = 0; i < sizeof(long_options) / sizeof(long_options[0]); i++)
                {
                    if (long_options[i].val == c)
                    {
                        long_options_index = (int)i;
                        break;
                    }
                }
                if (long_options_index < 0)
                {
                    /* getopt_long might have already printed an error message */
                    if (c != 63)
                        x265_log(nullptr, X265_LOG_WARNING, "internal error: short option '%c' has no long option\n", c);
                    return true;
                }
            }
            if (long_options_index < 0)
            {
                x265_log(nullptr, X265_LOG_WARNING, "short option '%c' unrecognized\n", c);
                return true;
            }
            bError |= api->scenecut_aware_qp_param_parse(globalParam, long_options[long_options_index].name, optarg) != 0;
            if (bError)
            {
                const char *name = long_options_index > 0 ? long_options[long_options_index].name : argv[optind - 2];
                x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", name, optarg);
                return true;
            }
        }
        if (optind < argc)
        {
            x265_log(nullptr, X265_LOG_ERROR, "extra unused scenecut-aware QP config arguments given <%s>\n", argv[optind]);
            return true;
        }
        return false;
    }

#if ENABLE_MULTIVIEW
    bool CLIOptions::parseMultiViewConfig(char** fn)
    {
        char line[CONFIG_LINE_BUFFER_SIZE];
        char* argLine;
        if (!rewindConfigFile(multiViewConfig, "Multiview config"))
            return false;
        int lineNumber = 0;
        int stagedNumViews = param->numViews;
        int stagedFormat = param->format;
        int stagedNumInput = 0;
        char stagedInputs[MAX_VIEWS][1024] = {{ 0 }};
        char** args = (char**)std::malloc(256 * sizeof(char*));
        if (!args)
        {
            x265_log(nullptr, X265_LOG_ERROR, "Unable to allocate multiview config arguments\n");
            return false;
        }
        while (std::fgets(line, sizeof(line), multiViewConfig))
        {
            lineNumber++;
            if (!validateConfigFileLine(multiViewConfig, "Multiview config", lineNumber, line, sizeof(line)))
            {
                std::free(args);
                return false;
            }
            char* entry = line;
            while (std::isspace((unsigned char)*entry)) entry++;
            if (*entry == '#' || *entry == '\0' || (std::strcmp(entry, "\r\n") == 0) || (std::strcmp(entry, "\n") == 0))
                continue;
            int index = (int)std::strcspn(line, "\r\n");
            line[index] = '\0';
            argLine = line;
            while (std::isspace((unsigned char)*argLine)) argLine++;
            char* start = std::strchr(argLine, '-');
            if (!start)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Missing multiview config arguments at line %d\n", lineNumber);
                std::free(args);
                return false;
            }
            int argCount = 0;
            char flag[] = "true";
            //Adding a dummy string to avoid file parsing error
            args[argCount++] = (char*)"x265";
            if (!tokenizeConfigFileArgs(start, args, 256, argCount, "Multiview config"))
            {
                std::free(args);
                return false;
            }
            if (rejectCliExitRequest(argCount, args, "Multiview config", lineNumber))
            {
                std::free(args);
                return false;
            }
            bool bError = false;
            bool bInvalid = false;
            for (optind = 0;;)
            {
                int long_options_index = -1;
                int c = getopt_long(argCount, args, short_options, long_options, &long_options_index);
                if (c == -1)
                    break;
                if (long_options_index < 0 && c > 0)
                {
                    for (size_t i = 0; i < sizeof(long_options) / sizeof(long_options[0]); i++)
                    {
                        if (long_options[i].val == c)
                        {
                            long_options_index = (int)i;
                            break;
                        }
                    }
                    if (long_options_index < 0)
                    {
                        /* getopt_long might have already printed an error message */
                        if (c != 63)
                            x265_log(nullptr, X265_LOG_WARNING, "internal error: short option '%c' has no long option\n", c);
                        bInvalid = true;
                        break;
                    }
                }
                if (long_options_index < 0)
                {
                    x265_log(nullptr, X265_LOG_WARNING, "short option '%c' unrecognized\n", c);
                    bInvalid = true;
                    break;
                }
                char nameBuf[64];
                const char* name = long_options[long_options_index].name;
                if (!name)
                    bError = true;
                else
                {
                    // skip -- prefix if provided
                    if (name[0] == '-' && name[1] == '-')
                        name += 2;
                    // s/_/-/g
                    if (std::strlen(name) + 1 < sizeof(nameBuf) && std::strchr(name, '_'))
                    {
                        char* ch;
                        std::memcpy(nameBuf, name, std::strlen(name) + 1);
                        while ((ch = std::strchr(nameBuf, '_')) != 0)
                            *ch = '-';
                        name = nameBuf;
                    }
                    if (!optarg)
                        optarg = flag;
                    else if (optarg[0] == '=')
                        optarg++;
#define OPT(STR) else if (!std::strcmp(name, STR))
                    if (0);
                    OPT("num-views")
                    {
                        int numViews = 0;
                        bool bNumViewsError = !parseCliIntOptarg(optarg, numViews);
                        bError |= bNumViewsError;
                        if (!bNumViewsError)
                        {
                            if (numViews < 1 || numViews > 2)
                            {
                                x265_log(nullptr, X265_LOG_ERROR, "Multiview config num-views must be between 1 and 2 at line %d\n", lineNumber);
                                bInvalid = true;
                                break;
                            }
                            stagedNumViews = numViews;
                        }
                    }
                    OPT("format")
                    {
                        int format = 0;
                        bool bFormatError = !parseCliIntOptarg(optarg, format);
                        bError |= bFormatError;
                        if (!bFormatError)
                        {
                            if (format < 0 || format > 2)
                            {
                                x265_log(nullptr, X265_LOG_ERROR, "Multiview config format must be 0 (normal), 1 (side-by-side), or 2 (over-under) at line %d\n", lineNumber);
                                bInvalid = true;
                                break;
                            }
                            stagedFormat = format;
                        }
                    }
                    OPT("input")
                    {
                        if (stagedNumInput >= MAX_VIEWS)
                        {
                            x265_log(nullptr, X265_LOG_ERROR, "too many multiview input files at line %d\n", lineNumber);
                            bInvalid = true;
                            break;
                        }
                        if (!copyCLIString(stagedInputs[stagedNumInput], 1024, optarg, "Multiview input filename"))
                        {
                            bInvalid = true;
                            break;
                        }
                        stagedNumInput++;
                    }
                    else
                    {
                        x265_log(nullptr, X265_LOG_ERROR, "Unsupported multiview config option '%s' at line %d\n", name, lineNumber);
                        bInvalid = true;
                        break;
                    }
#undef OPT
                }
                if (bError)
                {
                    const char* optname = long_options_index > 0 ? long_options[long_options_index].name : args[optind - 2];
                    x265_log(nullptr, X265_LOG_ERROR, "invalid argument: %s = %s\n", optname, optarg);
                    bInvalid = true;
                    break;
                }
            }
            if (optind < argCount)
            {
                x265_log(nullptr, X265_LOG_ERROR, "extra unused multiview config arguments given <%s> at line %d\n", args[optind], lineNumber);
                bInvalid = true;
            }
            if (bInvalid)
            {
                x265_log(nullptr, X265_LOG_ERROR, "Invalid multiview config arguments at line %d\n", lineNumber);
                std::free(args);
                return false;
            }
        }
        if (stagedNumInput != (stagedFormat ? 1 : stagedNumViews))
        {
            x265_log(nullptr, X265_LOG_ERROR, "Multiview config input count does not match format %d\n", stagedFormat);
            std::free(args);
            return false;
        }
        param->numViews = stagedNumViews;
        param->format = stagedFormat;
        for (int view = 0; view < stagedNumInput; view++)
        {
            if (!copyCLIString(fn[view], 1024, stagedInputs[view], "Multiview input filename"))
            {
                std::free(args);
                return false;
            }
        }
        std::free(args);
        return true;
    }

#endif

#ifdef __cplusplus
}
#endif
