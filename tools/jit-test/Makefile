#***************************************************************************************
# Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
# Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
#
# NEMU is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
#**************************************************************************************/

NEMU_HOME ?= $(abspath ../..)
CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror -D__ISA_riscv64__ -I$(NEMU_HOME)/lib-include
LDFLAGS ?= -ldl

TARGET = test_jit

all: $(TARGET)

$(TARGET): test_jit.c $(NEMU_HOME)/lib-include/difftest.h
	$(CC) $(CFLAGS) -o $@ test_jit.c $(LDFLAGS)

run: $(TARGET)
	./$(TARGET) $(NEMU_HOME)/build/riscv64-nemu-interpreter-so

clean:
	rm -f $(TARGET)

.PHONY: all run clean
