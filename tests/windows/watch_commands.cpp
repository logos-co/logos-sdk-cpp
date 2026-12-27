// tests/windows/watch_commands.cpp: prints the command file that the shared `watch_module` reads as it starts: the root
// and the schema response of its generated client, which it compares, and "noopen", for there is no provider here.
#include "meter_module_client.hpp"

#include <cstdint>
#include <cstdio>

namespace {

template <class Bytes>
void print_hex(const Bytes& bytes) {
    for (const std::uint8_t b : bytes) std::printf("%02x", static_cast<unsigned>(b));
    std::printf("\n");
}

}  // namespace

int main() {
    print_hex(::logos::client::MeterModuleClient::contract_root);
    print_hex(::logos::client::MeterModuleClient::schema_response);
    std::printf("noopen\n");
    return 0;
}
