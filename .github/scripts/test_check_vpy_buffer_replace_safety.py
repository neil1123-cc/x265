#!/usr/bin/env python3
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).with_name('check_vpy_buffer_replace_safety.py')

# Coverage probes used by the scan for VPY buffer replacement guardrails.
NORMALIZED_PROBES = (
    'VPYInput::load_vs must guard VapourSynth API discovery before clearing vpyFailed',
    'VPYInput::VPYInput must sanitize evaluateFile error text before logging script-load failures',
    'frameDoneCallback must publish the result, complete the request, and notify while holding the frame lock',
    'VPYInput::~VPYInput must drain pending callbacks before freeing input resources',
    'VPYInput::readPicture must wait for the next slot, fail on null frames, and advance under the frame lock',
)
CONSTANT_FORMAT_GUARD = 'if (format.colorFamily == cfUndefined || vi->width <= 0 || vi->height <= 0)'


def write_targets(root, contents):
    for relative, text in contents.items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def run_checker(repo_root):
    return subprocess.run(
        [sys.executable, str(CHECKER), str(repo_root)],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )


def expect_pass(result):
    if result.returncode != 0:
        raise AssertionError(result.stdout)


def expect_fail(result, expected):
    if result.returncode == 0:
        raise AssertionError(f'expected failure containing {expected!r}')
    if expected not in result.stdout:
        raise AssertionError(result.stdout)


def valid_cpp_text():
    return '\n'.join((
        'void VPYInput::load_vs()',
        '{',
        '    if (!getScriptAPI)',
        '        return;',
        '    vssapi = getScriptAPI(VS_MAKE_VERSION(4, 1));',
        '    if (!vssapi)',
        '        return;',
        '    vsapi = vssapi->getVSAPI(VS_MAKE_VERSION(4, 0));',
        '    if(!vsapi)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth API\\n");',
        '        return;',
        '    }',
        '    vpyFailed = false;',
        '}',
        'VPYInput::VPYInput(InputFileInfo& info)',
        '{',
        '    if (cancelled())',
        '    {',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    load_vs();',
        '    if (vpyFailed || cancelled())',
        '        return;',
        '    script = vssapi->createScript(nullptr);',
        '    if (cancelled() || !script)',
        '        return;',
        '    vssapi->evalSetWorkingDir(script, 1);',
        '    const int scriptResult = vssapi->evaluateFile(script, real_filename);',
        '    if (cancelled())',
        '    {',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    if (scriptResult)',
        '    {',
        '        const char* scriptError = vssapi->getError(script);',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "Can\'t evaluate script: %s\\n", scriptError ? scriptError : "unknown VapourSynth script error");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    node = vssapi->getOutputNode(script, 0);',
        '    if (cancelled())',
        '    {',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    if (!node || vsapi->getNodeType(node) != mtVideo)',
        '        return;',
        '    VSCore* core = vssapi->getCore(script);',
        '    if(!core)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth core\\n");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    VSCoreInfo coreInfo{};',
        '    vsapi->getCoreInfo(core, &coreInfo);',
        '    parallelRequests = (std::max)(1, coreInfo.numThreads);',
        '    const VSVideoInfo* vi = vsapi->getVideoInfo(node);',
        '    if(!vi)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth video info\\n");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    const VSVideoFormat& format = vi->format;',
        f'    {CONSTANT_FORMAT_GUARD}',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\\n");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    frame0 = vsapi->getFrame(nextFrame, node, errbuf, sizeof(errbuf));',
        '    if (cancelled())',
        '    {',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    if(!frame0)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "%s occurred while getting frame 0\\n", errbuf);',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    const VSMap* frameProps0 = vsapi->getFramePropertiesRO(frame0);',
        '    if(!frameProps0)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth frame properties for frame 0\\n");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    info.sarWidth = vsapi->mapNumElements(frameProps0, "_SARNum") > 0 ? vsapi->mapGetInt(frameProps0, "_SARNum", 0, nullptr) : 0;',
        '    info.depth = format.bitsPerSample;',
        '    bool supportedFormat = false;',
        '    supportedFormat = true;',
        '    if (!supportedFormat)',
        '    {',
        '        general_log(nullptr, "vpy", X265_LOG_ERROR, "not supported pixel type: %s\\n",',
        '                    vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");',
        '        vpyFailed = true;',
        '        return;',
        '    }',
        '    reorderFrames = new (std::nothrow) FrameSlot[capacity]{};',
        '    reorderFrames[nextFrame % reorderCapacity] = {frame0, true};',
        '    nextRequest = nextFrame + 1;',
        '    _info = info;',
        '}',
        'void VS_CC VPYInput::frameDoneCallback(void* userData, const VSFrame* frame, int n, VSNode*, const char*)',
        '{',
        '    auto* input = static_cast<VPYInput*>(userData);',
        '    std::lock_guard<std::mutex> lock(input->frameMutex);',
        '    if (!frame && !input->stopped && !input->cancelled())',
        '        input->asyncFailed = true;',
        '    input->reorderFrames[n % input->reorderCapacity] = {frame, true};',
        '    --input->requestsInFlight;',
        '    input->frameChanged.notify_all();',
        '}',
        'bool VPYInput::requestNextFrame()',
        '{',
        '    int n;',
        '    {',
        '        std::lock_guard<std::mutex> lock(frameMutex);',
        '        if (stopped || asyncFailed || cancelled() || nextRequest >= totalFrames ||',
        '            nextRequest - nextFrame >= reorderCapacity)',
        '            return false;',
        '        n = nextRequest++;',
        '        ++requestsInFlight;',
        '    }',
        '    vsapi->getFrameAsync(n, node, frameDoneCallback, this);',
        '    return true;',
        '}',
        'VPYInput::~VPYInput()',
        '{',
        '    {',
        '        std::unique_lock<std::mutex> lock(frameMutex);',
        '        stopped = true;',
        '        frameChanged.notify_all();',
        '        frameChanged.wait(lock, [this] { return requestsInFlight == 0; });',
        '    }',
        '    for (int i = 0; i < reorderCapacity; ++i)',
        '        if (reorderFrames[i].frame)',
        '            vsapi->freeFrame(reorderFrames[i].frame);',
        '    delete[] reorderFrames;',
        '    X265_FREE(frame_buffer);',
        '    if(frame0 && vsapi)',
        '    {',
        '        vsapi->freeFrame(frame0);',
        '        frame0 = nullptr;',
        '    }',
        '    if(node && vsapi)',
        '    {',
        '        vsapi->freeNode(node);',
        '        node = nullptr;',
        '    }',
        '    if (script)',
        '        vssapi->freeScript(script);',
        '    script = nullptr;',
        '    if(vss_library)',
        '        vs_close();',
        '}',
        'void VPYInput::startReader()',
        '{',
        '    if (vpyFailed || cancelled())',
        '        return;',
        '    for (int i = 0; i < parallelRequests && requestNextFrame(); ++i)',
        '    {}',
        '}',
        'void VPYInput::stopReader()',
        '{',
        '    std::lock_guard<std::mutex> lock(frameMutex);',
        '    stopped = true;',
        '    frameChanged.notify_all();',
        '}',
        'void VPYInput::release()',
        '{',
        '    delete this;',
        '}',
        'bool VPYInput::readPicture(x265_picture& pic)',
        '{',
        '    if (vpyFailed || cancelled() || isEof())',
        '        return false;',
        '    {',
        '        std::unique_lock<std::mutex> lock(frameMutex);',
        '        FrameSlot& slot = reorderFrames[nextFrame % reorderCapacity];',
        '        frameChanged.wait(lock, [this, &slot] { return stopped || cancelled() || slot.ready; });',
        '        if (stopped || cancelled())',
        '            return false;',
        '        currentFrame = slot.frame;',
        '        slot = {};',
        '    }',
        '    if(!currentFrame)',
        '    {',
        '        vpyFailed = true;',
        '        stopReader();',
        '        return false;',
        '    }',
        '    if (requiredFrameSize > frame_size || frame_buffer == nullptr)',
        '    {',
        '        uint8_t* newFrameBuffer = reinterpret_cast<uint8_t*>(x265_malloc(requiredFrameSize));',
        '        if (!newFrameBuffer)',
        '            return false;',
        '        X265_FREE(frame_buffer);',
        '        frame_buffer = newFrameBuffer;',
        '        frame_size = requiredFrameSize;',
        '    }',
        '    vsapi->freeFrame(currentFrame);',
        '    {',
        '        std::lock_guard<std::mutex> lock(frameMutex);',
        '        ++nextFrame;',
        '    }',
        '    requestNextFrame();',
        '}',
    )) + '\n'


def valid_header_text():
    return '\n'.join((
        '#include <condition_variable>',
        '#include <mutex>',
        'std::mutex frameMutex;',
        'std::condition_variable frameChanged;',
        'int requestsInFlight {0};',
        'bool isEof() const { return nextFrame >= totalFrames; }',
    )) + '\n'


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text(),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_pass(run_checker(root))

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': 'X265_FREE(frame_buffer);\n        frame_buffer = reinterpret_cast<uint8_t*>(x265_malloc(requiredFrameSize));\n',
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'forbidden VPY buffer replace safety regression')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    'frameChanged.wait(lock, [this, &slot] { return stopped || cancelled() || slot.ready; });',
                    'while (!!!reorderMap[nextFrame]) {}',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'forbidden VPY buffer replace safety regression: while (!!!reorderMap[nextFrame])')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if(!currentFrame)\n'
                    '    {\n'
                    '        vpyFailed = true;\n'
                    '        stopReader();\n'
                    '        return false;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: if(!currentFrame)')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text(),
                'source/input/vpy.h': valid_header_text().replace('#include <mutex>\n', '', 1),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame header guardrail: #include <mutex>')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if (script)\n'
                    '        vssapi->freeScript(script);\n'
                    '    script = nullptr;\n'
                    '    if(vss_library)\n'
                    '        vs_close();\n',
                    '    vssapi->freeScript(script);\n'
                    '    vs_close();\n',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'VPYInput::~VPYInput must guard partially initialized VapourSynth state before releasing it')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if(!vsapi)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth API\\n");\n'
                    '        return;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: if(!vsapi)')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if(!core)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth core\\n");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: if(!core)')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    f'    {CONSTANT_FORMAT_GUARD}\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\\n");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), f'missing VPY async frame guardrail: {CONSTANT_FORMAT_GUARD}')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    f'    {CONSTANT_FORMAT_GUARD}\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\\n");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n',
                    f'    {CONSTANT_FORMAT_GUARD}\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\\n");\n'
                    '        vpyFailed = true;\n'
                    '    }\n',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'VPYInput::VPYInput must fail fast on non-constant VapourSynth formats before bootstrapping frame 0 state')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '        const char* scriptError = vssapi->getError(script);\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: const char* scriptError = vssapi->getError(script);')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '        const char* scriptError = vssapi->getError(script);\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "Can\'t evaluate script: %s\\n", scriptError ? scriptError : "unknown VapourSynth script error");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n',
                    '        const char* scriptError = vssapi->getError(script);\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "Can\'t evaluate script: %s\\n", scriptError ? scriptError : "unknown VapourSynth script error");\n'
                    '        vpyFailed = true;\n'
                    '        vssapi->freeScript(script);\n'
                    '        return;\n',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'VPYInput::VPYInput must leave script cleanup to the destructor after evaluateFile failures')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if(!frameProps0)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth frame properties for frame 0\\n");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: if(!frameProps0)')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    bool supportedFormat = false;\n'
                    '    supportedFormat = true;\n'
                    '    if (!supportedFormat)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "not supported pixel type: %s\\n",\n'
                    '                    vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n'
                    '    reorderFrames = new (std::nothrow) FrameSlot[capacity]{};\n'
                    '    reorderFrames[nextFrame % reorderCapacity] = {frame0, true};\n'
                    '    nextRequest = nextFrame + 1;\n'
                    '    _info = info;\n',
                    '    reorderFrames = new (std::nothrow) FrameSlot[capacity]{};\n'
                    '    reorderFrames[nextFrame % reorderCapacity] = {frame0, true};\n'
                    '    nextRequest = nextFrame + 1;\n'
                    '    bool supportedFormat = false;\n'
                    '    supportedFormat = true;\n'
                    '    if (!supportedFormat)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "not supported pixel type: %s\\n",\n'
                    '                    vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n'
                    '    _info = info;\n',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'VPYInput::VPYInput must fail fast on non-constant VapourSynth formats before bootstrapping frame 0 state')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/input/vpy.cpp': valid_cpp_text().replace(
                    '    if (!supportedFormat)\n'
                    '    {\n'
                    '        general_log(nullptr, "vpy", X265_LOG_ERROR, "not supported pixel type: %s\\n",\n'
                    '                    vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");\n'
                    '        vpyFailed = true;\n'
                    '        return;\n'
                    '    }\n',
                    '',
                    1,
                ),
                'source/input/vpy.h': valid_header_text(),
            },
        )
        expect_fail(run_checker(root), 'missing VPY async frame guardrail: if (!supportedFormat)')

    async_regressions = (
        ('input->frameChanged.notify_all();', '',
         NORMALIZED_PROBES[2]),
        ('        ++requestsInFlight;\n    }', '    }\n    ++requestsInFlight;',
         'VPYInput::requestNextFrame must reserve a request under the frame lock before dispatch'),
        ('frameChanged.wait(lock, [this] { return requestsInFlight == 0; });', '',
         NORMALIZED_PROBES[3]),
        ('return stopped || cancelled() || slot.ready;',
         'return slot.ready;', NORMALIZED_PROBES[4]),
    )
    for before, after, diagnostic in async_regressions:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_targets(
                root,
                {
                    'source/input/vpy.cpp': valid_cpp_text().replace(before, after, 1),
                    'source/input/vpy.h': valid_header_text(),
                },
            )
            expect_fail(run_checker(root), diagnostic)

    print('VPY buffer replace safety tests passed')


if __name__ == '__main__':
    main()
