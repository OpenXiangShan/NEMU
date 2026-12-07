ifdef CONFIG_FPU_SOFT

SOFTFLOAT = resource/softfloat/build/softfloat.a

SOFTFLOAT_REPO_PATH = resource/softfloat/repo
SOFTFLOAT_REV := afdc157e71f0d97508301ac0965defead49c679b
ifeq ($(wildcard $(SOFTFLOAT_REPO_PATH)/COPYING.txt),)
ifdef CONFIG_CUSTOM_EVU
  $(shell git clone --no-checkout https://github.com/ucb-bar/berkeley-softfloat-3 $(SOFTFLOAT_REPO_PATH) >&2 && git -C $(SOFTFLOAT_REPO_PATH) checkout --detach $(SOFTFLOAT_REV) >&2)
  ifneq ($(.SHELLSTATUS),0)
    $(error Cannot initialize SoftFloat at $(SOFTFLOAT_REV))
  endif
else
  $(shell git clone --depth=1 https://github.com/ucb-bar/berkeley-softfloat-3 $(SOFTFLOAT_REPO_PATH) 1>&2)
endif
endif

SOFTFLOAT_HEADER := $(SOFTFLOAT_REPO_PATH)/source/include/softfloat.h
ifdef CONFIG_CUSTOM_EVU
ifneq ($(filter-out clean% %config,$(or $(MAKECMDGOALS),app)),)
  softfloat_missing := $(foreach fn,bf16_to_f64 f64_to_bf16,$(if $(shell grep -w $(fn) $(SOFTFLOAT_HEADER)),,$(fn)))
  ifneq ($(strip $(softfloat_missing)),)
    $(error EVU requires SoftFloat bf16_to_f64 and f64_to_bf16. Run git -C $(SOFTFLOAT_REPO_PATH) fetch origin $(SOFTFLOAT_REV) && git -C $(SOFTFLOAT_REPO_PATH) checkout --detach $(SOFTFLOAT_REV) && make clean-softfloat && make)
  endif
endif
endif

SOFTFLOAT_BUILD_PATH = $(abspath $(SOFTFLOAT_REPO_PATH)/build/Linux-x86_64-GCC)

INC_DIR += $(SOFTFLOAT_REPO_PATH)/source/include
INC_DIR += $(SOFTFLOAT_REPO_PATH)/source/$(SPECIALIZE_TYPE)
LIBS += $(SOFTFLOAT)

ifeq ($(ISA),riscv64)
SPECIALIZE_TYPE = RISCV
else
SPECIALIZE_TYPE = 8086-SSE
endif

ifdef CONFIG_SHARE
SOFTFLOAT_OPTS_DEFAULT = -DSOFTFLOAT_ROUND_ODD -DINLINE_LEVEL=5 \
  -DSOFTFLOAT_FAST_DIV32TO16 -DSOFTFLOAT_FAST_DIV64TO32
SOFTFLOAT_OPTS_OVERRIDE = SOFTFLOAT_OPTS="$(SOFTFLOAT_OPTS_DEFAULT) -fPIC"
endif

$(SOFTFLOAT): $(SOFTFLOAT_HEADER)
	SPECIALIZE_TYPE=$(SPECIALIZE_TYPE) $(SOFTFLOAT_OPTS_OVERRIDE) $(MAKE) -s -C $(SOFTFLOAT_BUILD_PATH) all
	mkdir -p $(@D)
	ln -sf $(SOFTFLOAT_BUILD_PATH)/softfloat.a $@

endif

clean-softfloat:
ifdef CONFIG_FPU_SOFT
	$(MAKE) -s -C $(SOFTFLOAT_BUILD_PATH) clean
endif

.PHONY: clean-softfloat
	
