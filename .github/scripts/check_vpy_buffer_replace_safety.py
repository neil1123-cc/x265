#!/usr/bin/env python3
import argparse
from pathlib import Path


TARGET_CPP = Path('source/input/vpy.cpp')
TARGET_H = Path('source/input/vpy.h')
CPP_REQUIRED_SNIPPETS = (
    'if (requiredFrameSize > frame_size || frame_buffer == nullptr)',
    'uint8_t* newFrameBuffer = reinterpret_cast<uint8_t*>(x265_malloc(requiredFrameSize));',
    'if (!newFrameBuffer)',
    'X265_FREE(frame_buffer);',
    'frame_buffer = newFrameBuffer;',
    'frame_size = requiredFrameSize;',
)
CPP_FORBIDDEN_SNIPPETS = (
    'X265_FREE(frame_buffer);\n        frame_buffer = reinterpret_cast<uint8_t*>(x265_malloc(requiredFrameSize));',
    'frame_size = 0;',
    'while (!!!reorderMap[nextFrame])',
    'currentFrame = reorderMap[nextFrame];',
    'currentFrame = reorderMap[frame];',
)
HEADER_REQUIRED_SNIPPETS = (
    '#include <condition_variable>',
    '#include <mutex>',
    'std::mutex frameMutex;',
    'std::condition_variable frameChanged;',
    'int requestsInFlight {0};',
    'bool isEof() const { return nextFrame >= totalFrames; }',
)
ASYNC_REQUIRED_SNIPPETS = (
    'vsapi = vssapi->getVSAPI(VS_MAKE_VERSION(4, 0));',
    'if(!vsapi)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth API\\n");',
    'const char* scriptError = vssapi->getError(script);',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "Can\'t evaluate script: %s\\n", scriptError ? scriptError : "unknown VapourSynth script error");',
    'VSCore* core = vssapi->getCore(script);',
    'if(!core)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth core\\n");',
    'vsapi->getCoreInfo(core, &coreInfo);',
    'const VSVideoInfo* vi = vsapi->getVideoInfo(node);',
    'if(!vi)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth video info\\n");',
    'if (format.colorFamily == cfUndefined || vi->width <= 0 || vi->height <= 0)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\\n");',
    'frame0 = vsapi->getFrame(nextFrame, node, errbuf, sizeof(errbuf));',
    'if(!frame0)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "%s occurred while getting frame 0\\n", errbuf);',
    'const VSMap* frameProps0 = vsapi->getFramePropertiesRO(frame0);',
    'if(!frameProps0)',
    'general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth frame properties for frame 0\\n");',
    'bool supportedFormat = false;',
    'supportedFormat = true;',
    'if (!supportedFormat)',
    'vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");',
    'reorderFrames = new (std::nothrow) FrameSlot[capacity]{};',
    'reorderFrames[nextFrame % reorderCapacity] = {frame0, true};',
    'nextRequest = nextFrame + 1;',
    'FrameSlot& slot = reorderFrames[nextFrame % reorderCapacity];',
    'currentFrame = slot.frame;',
    'slot = {};',
    'if(!currentFrame)',
    'frame0 = nullptr;',
    'if(frame0 && vsapi)',
    'if(node && vsapi)',
    'node = nullptr;',
    'vssapi->freeScript(script);',
    'script = nullptr;',
)


def check_file(path, required, forbidden, label):
    if not path.is_file():
        return [(path.as_posix(), 0, f'missing {label} file')]

    text = path.read_text(encoding='utf-8', errors='ignore')
    failures = []
    for snippet in forbidden:
        if snippet in text:
            failures.append((path.as_posix(), 0, f'forbidden {label} regression: {snippet}'))
    for snippet in required:
        if snippet not in text:
            failures.append((path.as_posix(), 0, f'missing {label} guardrail: {snippet}'))
    return failures


def extract_braced_block(text, signature):
    start = text.find(signature)
    if start == -1:
        return text
    brace_start = text.find('{', start)
    if brace_start == -1:
        return text[start:]
    depth = 0
    for idx in range(brace_start, len(text)):
        char = text[idx]
        if char == '{':
            depth += 1
        elif char == '}':
            depth -= 1
            if depth == 0:
                return text[start:idx + 1]
    return text[start:]


def in_order(text, *snippets):
    start = 0
    for snippet in snippets:
        pos = text.find(snippet, start)
        if pos == -1:
            return False
        start = pos + len(snippet)
    return True


def check_async_flow(path):
    text = path.read_text(encoding='utf-8', errors='ignore')
    failures = []

    load_text = extract_braced_block(text, 'void VPYInput::load_vs()')
    if not in_order(
        load_text,
        'if (!getScriptAPI)',
        'return;',
        'vssapi = getScriptAPI(VS_MAKE_VERSION(4, 1));',
        'if (!vssapi)',
        'return;',
        'vsapi = vssapi->getVSAPI(VS_MAKE_VERSION(4, 0));',
        'if(!vsapi)',
        'return;',
        'vpyFailed = false;',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::load_vs must guard VapourSynth API discovery before clearing vpyFailed'))

    ctor_text = extract_braced_block(text, 'VPYInput::VPYInput(InputFileInfo& info)')
    cancelled_return = 'if (cancelled())\n    {\n        vpyFailed = true;\n        return;\n    }'
    if not in_order(
        ctor_text,
        cancelled_return,
        'load_vs();',
        'if (vpyFailed || cancelled())',
        'script = vssapi->createScript(nullptr);',
        'if (cancelled() || !script)',
        'return;',
        'vssapi->evalSetWorkingDir(script, 1);',
        'const int scriptResult = vssapi->evaluateFile(script, real_filename);',
        cancelled_return,
        'if (scriptResult)',
        'node = vssapi->getOutputNode(script, 0);',
        cancelled_return,
        'if (!node || vsapi->getNodeType(node) != mtVideo)',
        'return;',
        'frame0 = vsapi->getFrame(nextFrame, node, errbuf, sizeof(errbuf));',
        cancelled_return,
        'const VSMap* frameProps0 = vsapi->getFramePropertiesRO(frame0);',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput initialization must stop at synchronous cancellation boundaries'))
    evaluate_file_pos = ctor_text.find('const int scriptResult = vssapi->evaluateFile(script, real_filename);')
    script_error_pos = ctor_text.find('const char* scriptError = vssapi->getError(script);', evaluate_file_pos if evaluate_file_pos != -1 else 0)
    script_log_pos = ctor_text.find('general_log(nullptr, "vpy", X265_LOG_ERROR, "Can\'t evaluate script: %s\\n", scriptError ? scriptError : "unknown VapourSynth script error");', script_error_pos if script_error_pos != -1 else 0)
    script_fail_pos = ctor_text.find('vpyFailed = true;', script_log_pos if script_log_pos != -1 else 0)
    script_return_pos = ctor_text.find('return;', script_fail_pos if script_fail_pos != -1 else 0)
    node_pos = ctor_text.find('node = vssapi->getOutputNode(script, 0);', script_return_pos if script_return_pos != -1 else 0)
    evaluate_fail_text = ctor_text[evaluate_file_pos:node_pos if node_pos != -1 else None]
    if -1 in (evaluate_file_pos, script_error_pos, script_log_pos, script_fail_pos, script_return_pos, node_pos) or not (
        evaluate_file_pos < script_error_pos < script_log_pos < script_fail_pos < script_return_pos < node_pos
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::VPYInput must sanitize evaluateFile error text before logging script-load failures'))
    if 'vssapi->freeScript(script);' in evaluate_fail_text:
        failures.append((path.as_posix(), 0, 'VPYInput::VPYInput must leave script cleanup to the destructor after evaluateFile failures'))

    format_setup = (
        'VSCore* core = vssapi->getCore(script);',
        'if(!core)',
        'failed to get VapourSynth core',
        'vsapi->getCoreInfo(core, &coreInfo);',
        'parallelRequests = (std::max)(1, coreInfo.numThreads);',
        'const VSVideoInfo* vi = vsapi->getVideoInfo(node);',
        'if(!vi)',
        'failed to get VapourSynth video info',
        'const VSVideoFormat& format = vi->format;',
        'if (format.colorFamily == cfUndefined || vi->width <= 0 || vi->height <= 0)',
        'only constant video formats are supported',
        'vpyFailed = true;',
        'return;',
        'frame0 = vsapi->getFrame(nextFrame, node, errbuf, sizeof(errbuf));',
        'if(!frame0)',
        'occurred while getting frame 0',
        'const VSMap* frameProps0 = vsapi->getFramePropertiesRO(frame0);',
        'if(!frameProps0)',
        'failed to get VapourSynth frame properties for frame 0',
        'info.sarWidth =',
        'info.depth = format.bitsPerSample;',
        'bool supportedFormat = false;',
        'if (!supportedFormat)',
        'not supported pixel type',
        'reorderFrames[nextFrame % reorderCapacity] = {frame0, true};',
        'nextRequest = nextFrame + 1;',
        '_info = info;',
    )
    if not in_order(ctor_text, *format_setup) or not in_order(
        ctor_text,
        'not supported pixel type',
        'vpyFailed = true;',
        'return;',
        'reorderFrames = new (std::nothrow) FrameSlot[capacity]{};',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::VPYInput must fail fast on non-constant VapourSynth formats before bootstrapping frame 0 state'))

    callback_text = extract_braced_block(text, 'void VS_CC VPYInput::frameDoneCallback(')
    callback_lock = (
        '\n    auto* input = static_cast<VPYInput*>(userData);\n'
        '    std::lock_guard<std::mutex> lock(input->frameMutex);'
    )
    if not callback_text.partition('{')[2].startswith(callback_lock) or not in_order(
        callback_text,
        'if (!frame && !input->stopped && !input->cancelled())',
        'input->asyncFailed = true;',
        'input->reorderFrames[n % input->reorderCapacity] = {frame, true};',
        '--input->requestsInFlight;',
        'input->frameChanged.notify_all();',
    ):
        failures.append((path.as_posix(), 0, 'frameDoneCallback must publish the result, complete the request, and notify while holding the frame lock'))

    request_text = extract_braced_block(text, 'bool VPYInput::requestNextFrame()')
    if not in_order(
        request_text,
        'std::lock_guard<std::mutex> lock(frameMutex);',
        'if (stopped || asyncFailed || cancelled() || nextRequest >= totalFrames ||',
        'nextRequest - nextFrame >= reorderCapacity)',
        'return false;',
        'n = nextRequest++;',
        '++requestsInFlight;\n    }\n'
        '    vsapi->getFrameAsync(n, node, frameDoneCallback, this);',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::requestNextFrame must reserve a request under the frame lock before dispatch'))

    start_text = extract_braced_block(text, 'void VPYInput::startReader()')
    if not in_order(start_text, 'if (vpyFailed || cancelled())', 'return;',
                    'i < parallelRequests && requestNextFrame()'):
        failures.append((path.as_posix(), 0, 'VPYInput::startReader must guard failed input and bound initial prefetch'))

    stop_text = extract_braced_block(text, 'void VPYInput::stopReader()')
    if not in_order(stop_text, 'std::lock_guard<std::mutex> lock(frameMutex);',
                    'stopped = true;', 'frameChanged.notify_all();'):
        failures.append((path.as_posix(), 0, 'VPYInput::stopReader must publish the stop and wake waiters'))

    dtor_text = extract_braced_block(text, 'VPYInput::~VPYInput()')
    if not in_order(
        dtor_text,
        'if(frame0 && vsapi)',
        'vsapi->freeFrame(frame0);',
        'frame0 = nullptr;',
        'if(node && vsapi)',
        'vsapi->freeNode(node);',
        'node = nullptr;',
        'if (script)',
        'vssapi->freeScript(script);',
        'script = nullptr;',
        'if(vss_library)',
        'vs_close();',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::~VPYInput must guard partially initialized VapourSynth state before releasing it'))

    if not in_order(
        dtor_text,
        'std::unique_lock<std::mutex> lock(frameMutex);',
        'stopped = true;',
        'frameChanged.notify_all();',
        'frameChanged.wait(lock, [this] { return requestsInFlight == 0; });',
        'vsapi->freeFrame(reorderFrames[i].frame);',
        'delete[] reorderFrames;',
        'X265_FREE(frame_buffer);',
        'vsapi->freeNode(node);',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::~VPYInput must drain pending callbacks before freeing input resources'))

    read_text = extract_braced_block(text, 'bool VPYInput::readPicture(x265_picture& pic)')
    if not in_order(
        read_text,
        'if (vpyFailed || cancelled() || isEof())',
        'std::unique_lock<std::mutex> lock(frameMutex);',
        'FrameSlot& slot = reorderFrames[nextFrame % reorderCapacity];',
        'frameChanged.wait(lock, [this, &slot] { return stopped || cancelled() || slot.ready; });',
        'if (stopped || cancelled())',
        'return false;',
        'currentFrame = slot.frame;',
        'slot = {};',
        'if(!currentFrame)',
        'vpyFailed = true;',
        'stopReader();',
        'return false;',
        'vsapi->freeFrame(currentFrame);',
        'std::lock_guard<std::mutex> lock(frameMutex);',
        '++nextFrame;',
        'requestNextFrame();',
    ):
        failures.append((path.as_posix(), 0, 'VPYInput::readPicture must wait for the next slot, fail on null frames, and advance under the frame lock'))

    return failures


def check_repo(repo_root):
    repo_root = Path(repo_root)
    failures = []
    failures.extend(check_file(repo_root / TARGET_CPP, CPP_REQUIRED_SNIPPETS, CPP_FORBIDDEN_SNIPPETS, 'VPY buffer replace safety'))
    failures.extend(check_file(repo_root / TARGET_H, HEADER_REQUIRED_SNIPPETS, (), 'VPY async frame header'))

    cpp_path = repo_root / TARGET_CPP
    if cpp_path.is_file():
        failures.extend(check_file(cpp_path, ASYNC_REQUIRED_SNIPPETS, (), 'VPY async frame'))
        failures.extend(check_async_flow(cpp_path))

    return failures


def main():
    parser = argparse.ArgumentParser(description='Check VPY input buffer replace safety guardrails')
    parser.add_argument('repo_root', nargs='?', default='.')
    args = parser.parse_args()

    failures = check_repo(args.repo_root)
    if failures:
        for path, line, message in failures:
            if line:
                print(f'::error file={path},line={line}::{message}')
            else:
                print(f'::error file={path}::{message}')
        raise SystemExit(1)

    print('VPY buffer replace safety validated')


if __name__ == '__main__':
    main()
