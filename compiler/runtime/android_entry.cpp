#include "lang/native_abi.h"
#include <jni.h>

extern "C" int32_t syn_call(const uint8_t*, uint64_t, uint8_t*, uint64_t, uint32_t*);
extern "C" int32_t syn_limited(const uint8_t*, uint64_t, uint8_t*, uint64_t, uint64_t, uint64_t, uint32_t*);

namespace {
// A call may allocate or recurse, so never hold a critical JNI region.
class Bytes {
    JNIEnv* env;
    jbyteArray array;
    jbyte dummy{};
    jbyte* bytes;
    jint mode = JNI_ABORT;
public:
    const jsize size;
    Bytes(JNIEnv* env, jbyteArray array)
        : env(env), array(array), size(env->GetArrayLength(array)) {
        bytes = size ? env->GetByteArrayElements(array, nullptr) : &dummy;
    }
    Bytes(const Bytes&) = delete;
    Bytes& operator=(const Bytes&) = delete;
    ~Bytes() {
        if (size && bytes) env->ReleaseByteArrayElements(array, bytes, mode);
    }
    uint8_t* data() { return reinterpret_cast<uint8_t*>(bytes); }
    void commit() { mode = 0; }
};

jint invoke(JNIEnv* env, jbyteArray input, jbyteArray output, jlong steps, jlong depth, jintArray location) {
    if (location && env->GetArrayLength(location) < 1) return SYNTREL_BAD_ARGUMENT;
    uint32_t site = 0;
    jint status = SYNTREL_BAD_ARGUMENT;
    if (input && output && !env->IsSameObject(input, output) && steps >= 0 && depth >= 0) {
        Bytes in(env, input);
        if (!in.data()) return SYNTREL_INTERNAL; // preserve pending VM exceptions
        Bytes out(env, output);
        if (!out.data()) return SYNTREL_INTERNAL;
        status = location ? syn_limited(in.data(), in.size, out.data(), out.size, steps, depth, &site)
                          : syn_call(in.data(), in.size, out.data(), out.size, &site);
        if (status == SYNTREL_OK) out.commit();
    }
    if (location) {
        const jint value = static_cast<jint>(site);
        env->SetIntArrayRegion(location, 0, 1, &value);
    }
    return status;
}
}

extern "C" JNIEXPORT jint JNICALL SYN_JNI_CALL(JNIEnv* env, jclass, jbyteArray input, jbyteArray output) {
    return invoke(env, input, output, 0, 0, nullptr);
}

extern "C" JNIEXPORT jint JNICALL SYN_JNI_LIMITED(JNIEnv* env, jclass, jbyteArray input, jbyteArray output,
                                                 jlong steps, jlong depth, jintArray site) {
    if (!site) return SYNTREL_BAD_ARGUMENT;
    return invoke(env, input, output, steps, depth, site);
}
