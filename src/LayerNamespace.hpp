#pragma once

#include <string>
#include <unordered_set>

// hg.layer() namespace that whitelists every layer; exact match, no globbing.
inline const std::string LAYER_NAMESPACE_WILDCARD = "*";

[[nodiscard]] inline bool includesLayerNamespace(const std::string& name, const std::unordered_set<std::string>& include,
                                                 const std::unordered_set<std::string>& exclude) {
    return !exclude.contains(name) && (include.empty() || include.contains(LAYER_NAMESPACE_WILDCARD) || include.contains(name));
}
