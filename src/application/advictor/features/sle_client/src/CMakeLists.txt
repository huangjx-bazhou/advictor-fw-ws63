#===============================================================================
# @brief    cmake file for the Advictor SLE client feature source.
# Copyright (c) HiSilicon (Shanghai) Technologies Co. All rights reserved.
#===============================================================================
# 多个源文件必须写在同一条 set() 里：set(... PARENT_SCOPE) 是覆盖语义，
# 拆成多条时后一条会用当前作用域的 SOURCES（此处为空）覆盖父作用域，前一条的源文件会丢失。
set(SOURCES "${SOURCES}" "${CMAKE_CURRENT_SOURCE_DIR}/sle_client.c" "${CMAKE_CURRENT_SOURCE_DIR}/sle_ssapc.c" PARENT_SCOPE)
