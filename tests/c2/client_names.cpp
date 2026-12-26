// The generated client of a contract whose methods have the names of the client's own members
// (tests/c2/client_names.cddl). Each call and each of those members can still be used: a method named
// as one of the client's constants takes a trailing `_`, and one named as a function is an overload.
#include "client_names_module_client.hpp"

#include <cstdio>
#include <type_traits>
#include <utility>

namespace {

using Client = ::logos::client::ClientNamesModuleClient;
namespace cn = ::client_names;

template <class T>
using Answer = ::logos::sdk::Result<T>;

using C = const Client&;

// The calls.
static_assert(std::is_same_v<
              decltype(std::declval<C>().contract_root_(std::declval<const cn::Contract_root_request&>())),
              Answer<cn::Contract_root_response>>);
static_assert(std::is_same_v<
              decltype(std::declval<C>().schema_response_(std::declval<const cn::Schema_response_request&>())),
              Answer<cn::Schema_response_response>>);
static_assert(std::is_same_v<
              decltype(std::declval<C>().route_request(std::declval<const cn::Route_request_request&>())),
              Answer<cn::Route_request_response>>);
static_assert(std::is_same_v<
              decltype(std::declval<C>().access(std::declval<const cn::Access_request&>())),
              Answer<cn::Access_response>>);
static_assert(std::is_same_v<
              decltype(std::declval<C>().lease(std::declval<const cn::Lease_request&>())),
              Answer<cn::Lease_response>>);

// Their other forms have a prefix or a suffix, so they keep the method's name.
static_assert(std::is_same_v<
              decltype(std::declval<C>().contract_root_async(std::declval<const cn::Contract_root_request&>())),
              ::logos::sdk::AsyncCall<cn::Contract_root_response>>);

// The client's own members.
static_assert(std::is_same_v<decltype(std::declval<C>().route()), const ::logos::sdk::Route&>);
static_assert(std::is_same_v<decltype(std::declval<C>().lease()), const ::logos::sdk::RouteLease&>);
static_assert(std::is_same_v<decltype(Client::route_request()), ::logos::sdk::RouteRequest>);

}  // namespace

int main() {
    const auto request = Client::route_request();
    const auto two = Client::access({Client::method_root_access, Client::method_root_contract_root});
    const bool ok = request.contract_root == Client::contract_root &&
                    request.schema_cbor.size() == Client::schema_response.size() && two.size() == 2 &&
                    Client::access({}).empty();
    std::puts(ok ? "ok" : "FAIL: the client's own members");
    return ok ? 0 : 1;
}
