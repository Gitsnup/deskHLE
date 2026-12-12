/* JNI bridge between the Android UI and the DeskHLE core (core/hlew.h). */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "hlew.h"

JNIEXPORT jlong JNICALL
Java_org_deskhle_Native_open(JNIEnv *env, jclass cls, jbyteArray exe)
{
    jsize len = (*env)->GetArrayLength(env, exe);
    jbyte *buf = (*env)->GetByteArrayElements(env, exe, NULL);
    if (!buf) return 0;
    Hlew *h = hlew_open((const uint8_t *)buf, (size_t)len);
    (*env)->ReleaseByteArrayElements(env, exe, buf, JNI_ABORT);
    return (jlong)(intptr_t)h;
}

JNIEXPORT void JNICALL
Java_org_deskhle_Native_setFileRoot(JNIEnv *env, jclass cls, jlong handle, jstring dir)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    const char *path;
    if (!h || !dir) return;
    path = (*env)->GetStringUTFChars(env, dir, NULL);
    if (!path) return;
    hlew_set_file_root(h, path);
    (*env)->ReleaseStringUTFChars(env, dir, path);
}

JNIEXPORT jint JNICALL
Java_org_deskhle_Native_run(JNIEnv *env, jclass cls, jlong handle, jint maxSteps)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    if (!h) return 2;
    return (jint)hlew_run(h, (int)maxSteps);
}

JNIEXPORT jint JNICALL
Java_org_deskhle_Native_width(JNIEnv *env, jclass cls, jlong handle)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    return h ? (jint)hlew_screen_w(h) : 0;
}

JNIEXPORT jint JNICALL
Java_org_deskhle_Native_height(JNIEnv *env, jclass cls, jlong handle)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    return h ? (jint)hlew_screen_h(h) : 0;
}

JNIEXPORT jint JNICALL
Java_org_deskhle_Native_dirty(JNIEnv *env, jclass cls, jlong handle)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    return h ? (jint)hlew_take_dirty(h) : 0;
}

JNIEXPORT void JNICALL
Java_org_deskhle_Native_screen(JNIEnv *env, jclass cls, jlong handle, jintArray out)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    if (!h || !out) return;
    jsize len = (*env)->GetArrayLength(env, out);
    int w = hlew_screen_w(h), hh = hlew_screen_h(h);
    int n = w * hh;
    if (len < n) n = len;
    const uint32_t *src = hlew_screen(h);
    if (!src) return;
    jint *tmp = (jint *)malloc(sizeof(jint) * (size_t)n);
    if (!tmp) return;
    for (int i = 0; i < n; i++) {
        uint32_t p = src[i];
        if ((p >> 24) == 0) p |= 0xFF000000u;   /* opaque for Bitmap */
        tmp[i] = (jint)p;
    }
    (*env)->SetIntArrayRegion(env, out, 0, n, tmp);
    free(tmp);
}

JNIEXPORT void JNICALL
Java_org_deskhle_Native_mouse(JNIEnv *env, jclass cls, jlong handle, jint x, jint y, jint buttons)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    if (h) hlew_mouse(h, (int)x, (int)y, (int)buttons);
}

JNIEXPORT void JNICALL
Java_org_deskhle_Native_key(JNIEnv *env, jclass cls, jlong handle, jint vk, jint down)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    if (h) hlew_key(h, (int)vk, (int)down);
}

JNIEXPORT void JNICALL
Java_org_deskhle_Native_close(JNIEnv *env, jclass cls, jlong handle)
{
    Hlew *h = (Hlew *)(intptr_t)handle;
    if (h) hlew_close(h);
}
