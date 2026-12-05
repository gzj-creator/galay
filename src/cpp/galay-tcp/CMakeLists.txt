add_library(galay-tcp
    protocol/tcp.cc
    stack/segment.cc
    stack/stack.cc
    stack/stack_receive.cc
    stack/stack_timers.cc
    stack/timer_wheel.cc
)
add_library(galay::tcp ALIAS galay-tcp)

target_compile_features(galay-tcp PUBLIC cxx_std_23)
target_compile_options(galay-tcp PRIVATE -Wall -Wextra)
target_link_libraries(galay-tcp PUBLIC galay::net)
set_target_properties(galay-tcp PROPERTIES EXPORT_NAME tcp)

galay_configure_cpp23_module(galay-tcp GALAY_TCP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_tcp.cppm
    LINK_LIBRARIES galay::net
)
set(GALAY_TCP_CPP23_MODULES_EFFECTIVE "${GALAY_TCP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
