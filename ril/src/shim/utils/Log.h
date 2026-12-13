#pragma once
#include <android/log.h>
#ifndef LOG_TAG
#define LOG_TAG NULL
#endif
#define RLOGD(...) __android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define RLOGI(...) __android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define RLOGW(...) __android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define RLOGE(...) __android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGD RLOGD
#define ALOGI RLOGI
#define ALOGW RLOGW
#define ALOGE RLOGE
#define ALOGV(...) ((void)0)
