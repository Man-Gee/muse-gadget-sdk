# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.16)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/project.cmake")
project(muse-gadget)
if(CONFIG_MUSE_BOARD_ZECTRIX_NOTE4 AND COMMAND idf_build_get_property)
    # GCC 15.2 under -Os (CONFIG_COMPILER_OPTIMIZATION_SIZE) skips -O2 inlining,
    # surfacing middle-end VRP/snprintf truncation warnings in upstream files under -Werror.
    idf_build_get_property(_note4_build_components BUILD_COMPONENTS)
    foreach(_note4_comp IN LISTS _note4_build_components)
        idf_component_get_property(_note4_lib ${_note4_comp} COMPONENT_LIB)
        if(TARGET "${_note4_lib}")
            get_target_property(_note4_lib_type "${_note4_lib}" TYPE)
            if(NOT _note4_lib_type STREQUAL "INTERFACE_LIBRARY")
                target_compile_options("${_note4_lib}" PRIVATE
                    -Wno-error=maybe-uninitialized
                    -Wno-error=uninitialized
                    -Wno-error=format-truncation
                    -Wno-error=format-overflow
                    -Wno-error=stringop-truncation
                    -Wno-error=stringop-overflow
                    -Wno-error=array-bounds
                    -Wno-error=restrict)
            endif()
        endif()
    endforeach()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/cmake/validate_config.cmake")
