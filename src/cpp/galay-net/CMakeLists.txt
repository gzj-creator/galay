add_library(galay-net
    protocol/ethernet.cc
    protocol/ipv4.cc
    protocol/icmp.cc
)
add_library(galay::net ALIAS galay-net)

target_compile_features(galay-net PUBLIC cxx_std_23)
target_compile_options(galay-net PRIVATE -Wall -Wextra)
target_include_directories(galay-net PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(galay-net PROPERTIES EXPORT_NAME net)

galay_configure_cpp23_module(galay-net GALAY_NET_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_net.cppm
)
set(GALAY_NET_CPP23_MODULES_EFFECTIVE "${GALAY_NET_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
