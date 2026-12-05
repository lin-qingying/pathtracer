// M0.5 JNI bridge prototype.
// Receives a direct ByteBuffer written by Java using FrameLayout offsets,
// reinterprets it as the generated fixed-layout FrameData, validates and reads it.
// Measures C++ read cost over N iterations.

#include <jni.h>

#include <chrono>
#include <cstdint>
#include <cstdio>

#include "frame_generated.h"

using namespace mcptracer;

extern "C" {

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_FrameBridge_nativeOnFrame(
        JNIEnv* env, jclass /*clazz*/, jobject buffer, jint iterations) {
    if (buffer == nullptr) return -1;

    void* raw = env->GetDirectBufferAddress(buffer);
    jlong cap = env->GetDirectBufferCapacity(buffer);
    if (raw == nullptr || cap < static_cast<jlong>(sizeof(FrameData))) return -2;

    const FrameData* frame = static_cast<const FrameData*>(raw);
    if (frame->header.magic != FRAME_MAGIC) return -3;
    if (frame->header.version != FRAME_VERSION) return -4;
    if (frame->header.byte_size != sizeof(FrameData)) return -5;

    // Read hot fields; accumulate so the compiler cannot elide the loop.
    double acc = 0.0;
    auto t0 = std::chrono::steady_clock::now();
    for (jint i = 0; i < iterations; ++i) {
        acc += frame->camera.position.x;
        acc += frame->camera.position.y;
        acc += frame->camera.position.z;
        acc += frame->camera.game_time;
        for (uint32_t e = 0; e < 1; ++e) {
            acc += frame->camera.view.m[e];
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();

    // iterations <= 0 means benchmark mode: validate but skip per-call printf.
    if (iterations > 0) {
        std::printf(
            "[M0.5][native] magic=0x%08X version=%u size=%u frame=%u "
            "pos=(%.3f,%.3f,%.3f) time=%.3f weather=%u viewport=%dx%d "
            "iterations=%d acc=%.3f read_ns_total=%.0f read_ns_per=%.2f\n",
            frame->header.magic, frame->header.version, frame->header.byte_size,
            frame->header.frame_index,
            frame->camera.position.x, frame->camera.position.y, frame->camera.position.z,
            frame->camera.game_time, frame->camera.weather,
            frame->viewport.width, frame->viewport.height,
            iterations, acc, ns, iterations > 0 ? ns / iterations : 0.0);
        std::fflush(stdout);
    }

    return 0;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_FrameBridge_nativeStructSize(JNIEnv*, jclass) {
    return static_cast<jint>(sizeof(FrameData));
}

}  // extern "C"
