add_library(galay-arp protocol/arp.cc)
add_library(galay::arp ALIAS galay-arp)

target_compile_features(galay-arp PUBLIC cxx_std_23)
target_compile_options(galay-arp PRIVATE -Wall -Wextra)
target_link_libraries(galay-arp PUBLIC galay::net)
set_target_properties(galay-arp PROPERTIES EXPORT_NAME arp)

galay_configure_cpp23_module(galay-arp GALAY_ARP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_arp.cppm
    LINK_LIBRARIES galay::net
)
set(GALAY_ARP_CPP23_MODULES_EFFECTIVE "${GALAY_ARP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
