#===============================================================================
# @brief    cmake file
# Copyright (c) HiSilicon (Shanghai) Technologies Co., Ltd. 2023-2023. All rights reserved.
#===============================================================================
set(COMPONENT_NAME "advictor")

set(SOURCES
)

set(PUBLIC_HEADER
)

if(DEFINED CONFIG_ENABLE_FEATURES)
    add_subdirectory_if_exist(features)
endif()

set(WHOLE_LINK
    true
)

set(MAIN_COMPONENT
    false
)

if(DEFINED CONFIG_ENABLE_FEATURES)
    install_sdk("${CMAKE_CURRENT_SOURCE_DIR}/features" "*")
endif()

build_component()
