#include <format>

import galay.tracing;

int main() {
    auto span = galay::tracing::start_span("checkout");
    galay::tracing::log_info("order accepted {}", 123);
}
