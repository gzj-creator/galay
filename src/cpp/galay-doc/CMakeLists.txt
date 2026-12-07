if(NOT TARGET galay::http OR NOT TARGET galay::serde)
    message(FATAL_ERROR "galay-doc requires galay::http and galay::serde (serde 0.4.0)")
endif()

file(GLOB GALAY_DOC_SOURCES CONFIGURE_DEPENDS "*.cc")
add_library(galay-doc ${GALAY_DOC_SOURCES})
add_library(galay::doc ALIAS galay-doc)
set_target_properties(galay-doc PROPERTIES EXPORT_NAME doc)
target_compile_features(galay-doc PUBLIC cxx_std_23)
target_include_directories(galay-doc PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(galay-doc PUBLIC galay::http serde::serde)

set(_galay_doc_module_links galay::http serde::serde)
set(_galay_doc_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    galay_apply_cpp_module_macros(galay-doc)
    list(APPEND _galay_doc_module_links galay::ssl)
    list(APPEND _galay_doc_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-doc GALAY_DOC_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_doc.cppm
    LINK_LIBRARIES ${_galay_doc_module_links}
    COMPILE_DEFINITIONS ${_galay_doc_module_defs}
)
set(GALAY_DOC_CPP23_MODULES_EFFECTIVE "${GALAY_DOC_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
