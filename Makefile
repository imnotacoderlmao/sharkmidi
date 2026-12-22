CC ?= gcc
BUILD_DIR := build
comma := ,

to_lower = $(shell printf '%s' "$(1)" | tr '[:upper:]' '[:lower:]')
to_upper = $(shell printf '%s' "$(1)" | tr '[:lower:]' '[:upper:]')

do_compile_native ?= false
multiprocessing ?= false
debug ?= false
use_tsc ?= false
headless ?= false
do_zstd ?= false
stats_thread ?= false
dont_overlap_remove ?= false
builtin_synth ?= true

IS_NATIVE   := $(call to_lower,$(do_compile_native))
USE_OPENMP  := $(call to_lower,$(multiprocessing))
IS_DEBUG    := $(call to_lower,$(debug))
USE_TSC     := $(call to_lower,$(use_tsc))
IS_HEADLESS := $(call to_lower,$(headless))
ZSTD_ON     := $(call to_lower,$(do_zstd))
STATS_THREAD:= $(call to_lower,$(stats_thread))
NO_OVERLAP_RM:= $(call to_lower,$(dont_overlap_remove))
BUILTIN     := $(call to_lower,$(builtin_synth))

IS_MINGW := $(findstring mingw,$(shell $(CC) -dumpmachine))$(findstring w64,$(shell $(CC) -dumpmachine))

CFLAGS  := -Wall -Wextra -ffunction-sections -fdata-sections
LDFLAGS := -pthread -lm

ifeq ($(IS_DEBUG),true)
    CFLAGS  += -g -O0 -fno-omit-frame-pointer -fsanitize=address,undefined
    LDFLAGS += -g -fsanitize=address,undefined
else
    CFLAGS  += -O3 -fstrict-overflow -fno-math-errno -flto=auto \
               -fno-stack-protector -fno-semantic-interposition -fno-plt \
               -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-ident
    LDFLAGS += -Wl,-rpath,'$$ORIGIN' -Wl,--gc-sections -Wl,--build-id=none -flto=auto -s
endif

ifeq (${ZSTD_ON}, true)
    CFLAGS += -DZSTD_EVENTS
    LDFLAGS += -lzstd
endif

ifeq ($(USE_TSC),true)
    CFLAGS += -DUSE_TSC_CLOCK
endif

ifeq ($(STATS_THREAD),true)
    CFLAGS += -DDEDICATED_STATS_THREAD
endif

ifeq ($(NO_OVERLAP_RM),true)
    CFLAGS += -DDONT_OVERLAP_REMOVE
endif

ifeq ($(BUILTIN),true)
    CFLAGS += -DBUILTIN_SYNTH
    ifeq ($(IS_MINGW),)
        LDFLAGS += -ldl
    endif
endif

ifeq ($(IS_NATIVE),true)
    CFLAGS += -march=native
endif

ifeq ($(USE_OPENMP),true)
    CFLAGS  += -fopenmp
    LDFLAGS += -fopenmp
endif

SRC_DIRS := . parse playback synth third_party
SRCS     := $(foreach dir,$(SRC_DIRS),$(wildcard $(dir)/*.c))

ifeq ($(IS_HEADLESS),false)
    CFLAGS += -DNOT_HEADLESS
    SRCS   += $(wildcard render/*.c) $(wildcard third_party/glad/src/*.c)
endif

# ---- libraries that are not in this repo ----
# used from where the compiler finds them, or from the folder in MINIAUDIO_DIR / GLFW_DIR. only looked for when they are needed
MINIAUDIO_DIR ?=
GLFW_WIN_DIR  ?=
GLFW_DIR      ?= $(if $(IS_MINGW),$(GLFW_WIN_DIR))

has_header = $(shell echo | $(CC) $(2) -E -include $(1) -x c - >/dev/null 2>&1 && echo yes)
has_file   = $(shell ls $(1) >/dev/null 2>&1 && echo yes)

GOALS     := $(filter-out clean,$(or $(MAKECMDGOALS),all))
APP_GOALS := $(filter-out sharksynth,$(GOALS))

ifneq ($(filter sharksynth,$(GOALS))$(if $(filter true,$(BUILTIN)),$(APP_GOALS)),)
    ifneq ($(MINIAUDIO_DIR),)
        MINIAUDIO_SUB   := $(if $(call has_file,"$(MINIAUDIO_DIR)/miniaudio/miniaudio.h"),/miniaudio)
        MINIAUDIO_FOUND := $(call has_file,"$(MINIAUDIO_DIR)$(MINIAUDIO_SUB)/miniaudio.h")
        AUDIO_FLAGS     := -I"$(MINIAUDIO_DIR)$(MINIAUDIO_SUB)"
    else
        MINIAUDIO_FOUND := $(call has_header,miniaudio.h)$(call has_header,miniaudio/miniaudio.h)
        ifeq ($(MINIAUDIO_FOUND),)
            # it is only a header, so when compiling for windows the one of linux is fine
            MINIAUDIO_FOUND := $(wildcard /usr/include/miniaudio/miniaudio.h)
            AUDIO_FLAGS     := -I/usr/include/miniaudio
        endif
    endif
    ifeq ($(MINIAUDIO_FOUND),)
        $(error miniaudio.h not found$(if $(MINIAUDIO_DIR), in "$(MINIAUDIO_DIR)"). install miniaudio (arch: miniaudio, debian/ubuntu: libminiaudio-dev), or download miniaudio.h from https://github.com/mackron/miniaudio and run make MINIAUDIO_DIR=(the folder it is in). sharkmidi can also do without: builtin_synth=false)
    endif
endif

ifeq ($(IS_HEADLESS),false)
ifneq ($(APP_GOALS),)
    ifneq ($(GLFW_DIR),)
        CFLAGS     += -I"$(GLFW_DIR)/include"
        GLFW_FLAGS := -L"$(GLFW_DIR)/lib-mingw-w64" -L"$(GLFW_DIR)/lib" -L"$(GLFW_DIR)/lib64"
        GLFW_FOUND := $(call has_file,"$(GLFW_DIR)/include/GLFW/glfw3.h")
    else
        GLFW_FOUND := $(call has_header,GLFW/glfw3.h,-DGLFW_INCLUDE_NONE)
    endif
    ifeq ($(GLFW_FOUND),)
        $(error GLFW/glfw3.h not found$(if $(GLFW_DIR), in "$(GLFW_DIR)/include"). install glfw (arch: glfw, debian/ubuntu: libglfw3-dev), or download it from https://www.glfw.org/download and run make GLFW_DIR=(the folder with include in it). headless=true does without)
    endif
    ifneq ($(IS_MINGW),)
        GLFW_FLAGS += -lglfw3 -mconsole -lopengl32 -lgdi32 -luser32 -lkernel32
    else ifneq ($(if $(GLFW_DIR),$(call has_file,"$(GLFW_DIR)/lib/libglfw3.a")$(call has_file,"$(GLFW_DIR)/lib64/libglfw3.a")),)
        GLFW_FLAGS += -lglfw3 -lGL -ldl -lm
    else
        GLFW_FLAGS += -lglfw -lGL $(if $(GLFW_DIR),-Wl$(comma)-rpath$(comma)"$(GLFW_DIR)/lib" -Wl$(comma)-rpath$(comma)"$(GLFW_DIR)/lib64")
    endif
endif
endif

OBJS   := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS   := $(OBJS:.o=.d)
TARGET := $(BUILD_DIR)/sharkmidi$(if $(IS_MINGW),.exe,)

.PHONY: all clean sharksynth

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(GLFW_FLAGS)
	@printf "\nsharkmidi built!\n"
	@printf "do_compile_native   = %s\n" "$(call to_upper,$(IS_NATIVE))"
	@printf "multiprocessing     = %s\n" "$(call to_upper,$(USE_OPENMP))"
	@printf "debug               = %s\n" "$(call to_upper,$(IS_DEBUG))"
	@printf "use_tsc             = %s\n" "$(call to_upper,$(USE_TSC))"
	@printf "headless            = %s\n" "$(call to_upper,$(IS_HEADLESS))"
	@printf "do_zstd             = %s\n" "$(call to_upper,$(ZSTD_ON))"
	@printf "stats_thread        = %s\n" "$(call to_upper,$(STATS_THREAD))"
	@printf "dont_overlap_remove = %s\n" "$(call to_upper,$(NO_OVERLAP_RM))"
	@printf "builtin_synth       = %s\n" "$(call to_upper,$(BUILTIN))"

# miniaudio does little work while something plays, and is less than half as big like this
ifneq ($(IS_DEBUG),true)
    AUDIO_FLAGS += -Os
endif
$(BUILD_DIR)/synth/audio_io.o: CFLAGS += $(AUDIO_FLAGS)

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# sharksynth: the synth as a library that players use in place of OmniMIDI, see README. in a folder of its own, next to sharkmidi it would be loaded instead of OmniMIDI
SHARKSYNTH_LIB   := $(BUILD_DIR)/sharksynth/$(if $(IS_MINGW),OmniMIDI.dll,libOmniMIDI.so)
SHARKSYNTH_FLAGS := $(filter-out -DBUILTIN_SYNTH -DNOT_HEADLESS -fopenmp,$(CFLAGS)) -DSYNTH_LIVE -fvisibility=hidden $(if $(IS_MINGW),,-fPIC)
SHARKSYNTH_OBJS  := $(BUILD_DIR)/sharksynth/sharksynth.o $(BUILD_DIR)/sharksynth/audio_io.o

sharksynth: $(SHARKSYNTH_LIB)

$(SHARKSYNTH_LIB): $(SHARKSYNTH_OBJS)
	$(CC) -shared $(SHARKSYNTH_OBJS) -o $@ $(filter-out -fopenmp -lzstd,$(LDFLAGS)) $(if $(IS_MINGW),-static -lwinmm -lole32,-ldl)
	@printf "\n$@ built!\n"

$(BUILD_DIR)/sharksynth/%.o: synth/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SHARKSYNTH_FLAGS) $(if $(filter %audio_io.c,$<),$(AUDIO_FLAGS)) -MMD -MP -c $< -o $@

-include $(DEPS)
-include $(SHARKSYNTH_OBJS:.o=.d)

clean:
	rm -rf build/*.o build/parse build/playback build/synth build/render build/third_party build/sharksynth
