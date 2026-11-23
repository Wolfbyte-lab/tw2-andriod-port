#pragma once
using jobject=void*; using jstring=const char*; using jint=int; using jfloat=float;
#define JNIEXPORT
#define JNICALL
struct JNIEnv {
 const char* NewStringUTF(const char* s) { return s; }
};
