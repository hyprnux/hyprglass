#include "LayerNamespace.hpp"

#include <cassert>

int main() {
    const std::unordered_set<std::string> listed{"panel"};
    const std::unordered_set<std::string> excluded{"panel"};

    assert(includesLayerNamespace("panel", listed, {}));
    assert(!includesLayerNamespace("panel", listed, excluded));
    assert(!includesLayerNamespace("unknown", listed, {}));
    assert(includesLayerNamespace("unknown", {}, {}));
    assert(!includesLayerNamespace("panel", {}, excluded));
    assert(includesLayerNamespace("*", {"*"}, {}));
    assert(includesLayerNamespace("unknown", {"*"}, excluded));
    assert(!includesLayerNamespace("panel", {"*"}, excluded));
}
