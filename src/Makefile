SRC = $(shell find ./ -name '*.c')
OBJ = ../divinus
GIT_REV := $(shell git rev-parse --short HEAD)$(shell git diff --quiet HEAD || echo "-mod")

MOTION ?= off
PKG_CONFIG ?= pkg-config
ifeq ($(MOTION),off)
SRC := $(filter-out ./motion.c,$(SRC))
else ifeq ($(MOTION),cpu)
MD_FLAGS := -DRK_MOTION
else ifeq ($(MOTION),rve)
ifneq ($(MAKECMDGOALS),clean)
ifeq ($(shell $(PKG_CONFIG) --atleast-version=0.2.1 openrve && echo yes),)
$(error MOTION=rve requires openrve >= 0.2.1 in the target pkg-config path)
endif
MD_FLAGS := -DRK_MOTION -DMOTION_RVE $(shell $(PKG_CONFIG) --cflags openrve)
MD_LIBS := $(shell $(PKG_CONFIG) --libs openrve)
endif
else
$(error MOTION must be off, cpu or rve)
endif

.PHONY: clean divinus
divinus: $(OBJ)

$(OBJ): $(SRC:%.c=%.o)
	$(CC) $^ -rdynamic $(OPT) -DGIT_REV=\"$(GIT_REV)\" $(MD_LIBS) -o $@

# The selected mode affects AppConfig and must match across all objects.
.motion-$(MOTION):
	rm -f .motion-off .motion-cpu .motion-rve
	touch $@

ifneq ($(MOTION),off)
motion.o hal/plus/rk_hal.o: motion.h
endif

%.o: %.c Makefile .motion-$(MOTION)
	$(CC) -c $< $(OPT) $(MD_FLAGS) -DGIT_REV=\"$(GIT_REV)\" -o $@

clean:
	rm -f $(SRC:%.c=%.o) motion.o $(OBJ) .motion-off .motion-cpu .motion-rve
