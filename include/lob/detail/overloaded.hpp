#pragma once

namespace lob::detail {

// Builds one visitor out of several lambdas: std::visit(Overloaded{[](A){}, [](B){}}, variant).
template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

}  // namespace lob::detail
