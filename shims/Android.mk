LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := libshim_ion
LOCAL_SRC_FILES := ion.c
LOCAL_MULTILIB := 32
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := libshim_gralloc
LOCAL_SRC_FILES := gralloc.c
LOCAL_MULTILIB := 32
LOCAL_VENDOR_MODULE := true
LOCAL_SHARED_LIBRARIES := libhardware liblog
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := libshim_hwc
LOCAL_SRC_FILES := hwc.c
LOCAL_MULTILIB := 32
LOCAL_SHARED_LIBRARIES := libhardware liblog libsync
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := libshim_omx
LOCAL_SRC_FILES := omx.c
LOCAL_MULTILIB := 32
LOCAL_VENDOR_MODULE := true
LOCAL_SHARED_LIBRARIES := libdl liblog
LOCAL_LDFLAGS := -Wl,-z,global
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_SHARED_LIBRARY)
