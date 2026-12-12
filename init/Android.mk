LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE_TAGS := optional
LOCAL_C_INCLUDES := system/core/init
LOCAL_CPPFLAGS := -Wall -Wextra -Werror -std=gnu++1z
LOCAL_SRC_FILES := init_tcc897x.cpp
LOCAL_STATIC_LIBRARIES := libbase
LOCAL_MODULE := libinit_tcc897x

include $(BUILD_STATIC_LIBRARY)
