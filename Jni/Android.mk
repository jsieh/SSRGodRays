LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE    := SSRGodRays
LOCAL_SRC_FILES := SSRGodRays.cpp
LOCAL_C_INCLUDES += $(LOCAL_PATH)/include
LOCAL_CPPFLAGS  += -std=c++17 -O2 -fno-rtti -fno-exceptions
LOCAL_LDLIBS    += -llog -lEGL -lGLESv2 -ldl
include $(BUILD_SHARED_LIBRARY)
