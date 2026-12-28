#include "audio_client.hpp"

#include <jni.h>
#include <string>

namespace {
airwave::AudioClient g_client;

std::string jstring_to_std(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* chars = env->GetStringUTFChars(js, nullptr);
    std::string out(chars ? chars : "");
    if (chars) env->ReleaseStringUTFChars(js, chars);
    return out;
}
} // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_airwave_audio_NativeAudioBridge_start(
    JNIEnv* env, jobject,
    jstring host, jint port, jstring deviceName, jint targetLatencyMs, jboolean isUsb)
{
    return g_client.start(
        jstring_to_std(env, host),
        static_cast<uint16_t>(port),
        jstring_to_std(env, deviceName),
        static_cast<uint16_t>(targetLatencyMs),
        isUsb == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_airwave_audio_NativeAudioBridge_stop(JNIEnv*, jobject)
{
    g_client.stop();
}

JNIEXPORT void JNICALL
Java_com_airwave_audio_NativeAudioBridge_setTargetLatencyMs(JNIEnv*, jobject, jint ms)
{
    g_client.set_target_latency_ms(static_cast<uint16_t>(ms));
}

JNIEXPORT void JNICALL
Java_com_airwave_audio_NativeAudioBridge_setVolume(JNIEnv*, jobject, jfloat vol)
{
    g_client.set_volume(vol);
}

JNIEXPORT jdoubleArray JNICALL
Java_com_airwave_audio_NativeAudioBridge_getStats(JNIEnv* env, jobject)
{
    const auto s = g_client.get_stats();
    jdouble values[15] = {
        s.running ? 1.0 : 0.0,
        s.connected ? 1.0 : 0.0,
        s.rtt_ms,
        s.jitter_ms,
        s.target_delay_ms,
        s.buffer_ms,
        static_cast<double>(s.packets_received),
        static_cast<double>(s.recovered_frames),
        static_cast<double>(s.fec_used),
        static_cast<double>(s.plc_used),
        static_cast<double>(s.underruns),
        static_cast<double>(s.bitrate_kbps),
        static_cast<double>(s.redundancy),
        s.oboe_low_latency ? 1.0 : 0.0,
        s.oboe_exclusive ? 1.0 : 0.0,
    };
    jdoubleArray arr = env->NewDoubleArray(15);
    if (arr) {
        env->SetDoubleArrayRegion(arr, 0, 15, values);
    }
    return arr;
}

JNIEXPORT jstring JNICALL
Java_com_airwave_audio_NativeAudioBridge_getLastError(JNIEnv* env, jobject)
{
    const auto s = g_client.get_stats();
    return env->NewStringUTF(s.error.c_str());
}

JNIEXPORT jstring JNICALL
Java_com_airwave_audio_NativeAudioBridge_getDiagnosticsText(JNIEnv* env, jobject)
{
    const std::string text = g_client.get_diagnostics_text();
    return env->NewStringUTF(text.c_str());
}

} // extern "C"
