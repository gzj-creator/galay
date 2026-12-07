include_guard(GLOBAL)

# Configure native CMake FILE_SET CXX_MODULES support for a canonical galay-<module> target.
# - Sets `${out_effective_var}` in PARENT_SCOPE to ON when GALAY_ENABLE_CPP23_MODULES=ON
#   and the active CMake/generator/compiler supports C++23 modules.
# - When GALAY_INSTALL_CPP23_MODULE_INTERFACES=ON, attaches the module interfaces directly
#   to `${target}` as a PUBLIC FILE_SET CXX_MODULES.
# - When GALAY_INSTALL_CPP23_MODULE_INTERFACES=OFF, attaches them to an in-tree OBJECT
#   library `${target}-cpp23-modules` linked via $<BUILD_INTERFACE:...> so exported targets
#   never reference uninstalled .cppm files.
function(galay_configure_cpp23_module target out_effective_var)
    cmake_parse_arguments(ARG "" "" "FILES;LINK_LIBRARIES;COMPILE_DEFINITIONS" ${ARGN})

    set(_effective OFF)
    if(GALAY_ENABLE_CPP23_MODULES)
        if(CMAKE_VERSION VERSION_LESS 3.28)
            message(WARNING "GALAY_ENABLE_CPP23_MODULES=ON requires CMake >= 3.28 for ${target}; skipping module file set")
        elseif(NOT CMAKE_GENERATOR MATCHES "Ninja|Visual Studio")
            message(WARNING "GALAY_ENABLE_CPP23_MODULES=ON requires a C++ module-capable generator for ${target}; skipping module file set")
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
            message(WARNING "GALAY_ENABLE_CPP23_MODULES=ON is not enabled for AppleClang in this project; skipping ${target} module file set")
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
            message(WARNING "GALAY_ENABLE_CPP23_MODULES=ON requires Clang >= 17 for ${target}; skipping module file set")
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
            message(WARNING "GALAY_ENABLE_CPP23_MODULES=ON requires GCC >= 15 for ${target}; skipping module file set")
        else()
            set(_effective ON)
        endif()
    endif()

    if(_effective)
        if(MSVC)
            target_compile_options(${target} PUBLIC /std:c++23)
        else()
            target_compile_options(${target} PUBLIC -std=c++23)
        endif()
        target_compile_features(${target} PUBLIC cxx_std_23)
        if(GALAY_INSTALL_CPP23_MODULE_INTERFACES)
            target_sources(${target}
                PUBLIC
                    FILE_SET CXX_MODULES
                    BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/module
                    FILES ${ARG_FILES}
            )
            set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES ON)
        else()
            # Keep the module dependency visible to in-tree consumers without
            # exporting a file set whose source interface is not installed.
            set(_obj_target "${target}-cpp23-modules")
            add_library(${_obj_target} OBJECT)
            set_target_properties(${_obj_target} PROPERTIES
                POSITION_INDEPENDENT_CODE ${GALAY_BUILD_SHARED_LIBS}
            )
            if(MSVC)
                target_compile_options(${_obj_target} PUBLIC /std:c++23)
            else()
                target_compile_options(${_obj_target} PUBLIC -std=c++23)
            endif()
            target_compile_features(${_obj_target} PUBLIC cxx_std_23)
            target_include_directories(${_obj_target}
                PUBLIC
                    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
            )
            if(ARG_LINK_LIBRARIES)
                target_link_libraries(${_obj_target} PUBLIC ${ARG_LINK_LIBRARIES})
            endif()
            if(ARG_COMPILE_DEFINITIONS)
                target_compile_definitions(${_obj_target} PUBLIC ${ARG_COMPILE_DEFINITIONS})
            endif()
            target_sources(${_obj_target}
                PUBLIC
                    FILE_SET CXX_MODULES
                    BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/module
                    FILES ${ARG_FILES}
            )
            set_target_properties(${_obj_target} PROPERTIES CXX_SCAN_FOR_MODULES ON)
            target_link_libraries(${target} PUBLIC
                "$<BUILD_INTERFACE:${_obj_target}>"
            )
        endif()
    endif()

    set(${out_effective_var} "${_effective}" PARENT_SCOPE)
endfunction()
