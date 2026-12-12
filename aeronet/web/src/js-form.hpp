#pragma once

#include <quickjs.h>

#include <cstddef>

namespace aeronet::internal {

// The members of the form controls, on the prototype of the HTML elements: type, value, checked, defaultValue,
// defaultChecked, multiple, options, selectedIndex, selectedOptions, selected, defaultSelected. The value, the checked
// and the selected state that scripts give are apart from the attributes (see FormControls).
inline constexpr std::size_t kNbFormControlFunctions = 11;

extern const JSCFunctionListEntry kFormControlFunctions[kNbFormControlFunctions];

}  // namespace aeronet::internal
