add_library(galay-udp protocol/udp.cc)
add_library(galay::udp ALIAS galay-udp)

target_compile_features(galay-udp PUBLIC cxx_std_23)
target_compile_options(galay-udp PRIVATE -Wall -Wextra)
target_link_libraries(galay-udp PUBLIC galay::net)
set_target_properties(galay-udp PROPERTIES EXPORT_NAME udp)

galay_configure_cpp23_module(galay-udp GALAY_UDP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_udp.cppm
    LINK_LIBRARIES galay::net
)
set(GALAY_UDP_CPP23_MODULES_EFFECTIVE "${GALAY_UDP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
