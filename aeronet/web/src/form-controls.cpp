#include "form-controls.hpp"

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "html-node-ops.hpp"
#include "html-tree-walk.hpp"
#include "js-dom-bindings.hpp"

namespace aeronet::internal {

namespace {

// The <select> whose options include pOption, null if none. That of its group for an <optgroup>.
lxb_dom_node_t* SelectOf(const lxb_dom_node_t* pOption) noexcept {
  lxb_dom_node_t* pParent = pOption->parent;
  if (pParent != nullptr && IsHtmlTag<LXB_TAG_OPTGROUP>(pParent)) {
    pParent = pParent->parent;
  }
  return pParent != nullptr && IsHtmlTag<LXB_TAG_SELECT>(pParent) ? pParent : nullptr;
}

bool IsDisabledOption(lxb_dom_node_t* pOption) noexcept {
  return HasAttributeNamed(pOption, "disabled") ||
         (IsHtmlTag<LXB_TAG_OPTGROUP>(pOption->parent) && HasAttributeNamed(pOption->parent, "disabled"));
}

// Whether pSelect, without 'multiple', shows one option: its first enabled option is then selected when none is (HTML
// "display size" of 1).
bool IsDropDown(lxb_dom_node_t* pSelect) noexcept {
  std::string_view size = AttributeOf(pSelect, "size");
  // HTML "rules for parsing non-negative integers": a size that fails to parse is 1, as 0 is in browsers.
  size.remove_prefix(std::min(size.find_first_not_of(" \t\n\f\r"), size.size()));
  if (size.starts_with('+')) {
    size.remove_prefix(1);
  }
  uint32_t value = 0;
  const std::errc error = std::from_chars(size.data(), size.data() + size.size(), value).ec;
  return error != std::errc::result_out_of_range && value <= 1;
}

bool IsInputOfType(lxb_dom_node_t* pNode, std::string_view type) noexcept {
  return IsHtmlTag<LXB_TAG_INPUT>(pNode) && CaseInsensitiveEqual(AttributeOf(pNode, "type"), type);
}

bool IsRadio(lxb_dom_node_t* pNode) noexcept { return IsInputOfType(pNode, "radio"); }

// The form of pNode: its closest <form> ancestor, else the root of its tree.
lxb_dom_node_t* FormOrRootOf(lxb_dom_node_t* pNode) noexcept {
  while (pNode->parent != nullptr && !IsHtmlTag<LXB_TAG_FORM>(pNode)) {
    pNode = pNode->parent;
  }
  return pNode;
}

}  // namespace

bool FormControls::IsMultiple(lxb_dom_node_t* pSelect) noexcept { return HasAttributeNamed(pSelect, "multiple"); }

const FormControls::State* FormControls::find(const lxb_dom_node_t* pElement) const noexcept {
  const auto it = _states.find(pElement);
  return it == _states.end() ? nullptr : &it->second;
}

FormControls::State* FormControls::state(const lxb_dom_node_t* pElement, std::size_t growth) {
  const auto it = _states.find(pElement);
  const std::size_t memory = growth + (it == _states.end() ? kStateMemory : 0);
  if (!_pMemory->canHold(memory)) {
    return nullptr;
  }
  State& state = it == _states.end() ? _states[pElement] : it->second;
  _pMemory->charge(memory);
  return &state;
}

const RawChars32* FormControls::value(const lxb_dom_node_t* pControl) const noexcept {
  const State* pState = find(pControl);
  return pState != nullptr && pState->hasValue ? &pState->value : nullptr;
}

bool FormControls::setValue(const lxb_dom_node_t* pControl, std::string_view value) {
  const State* pFormer = find(pControl);
  const std::size_t former = pFormer == nullptr ? 0 : pFormer->value.capacity();
  State* pState = state(pControl, value.size() > former ? value.size() - former : 0);
  if (pState == nullptr) {
    return false;
  }
  if (value.size() < former / 2) {
    pState->value = RawChars32(value.size());  // gives back the memory of the former value
    _pMemory->release(former - value.size());
  }
  pState->value.assign(value);
  pState->hasValue = true;
  return true;
}

bool FormControls::setChoice(const lxb_dom_node_t* pElement, Choice choice) {
  State* pState = state(pElement, 0);
  if (pState == nullptr) {
    return false;
  }
  pState->choice = choice;
  return true;
}

bool FormControls::isMarked(lxb_dom_node_t* pElement, std::string_view name) const noexcept {
  const State* pState = find(pElement);
  return pState == nullptr || pState->choice == Choice::Default ? HasAttributeNamed(pElement, name)
                                                                : pState->choice == Choice::On;
}

// HTML "radio button group": the radio buttons of the same name in the same form.
template <class Fn>
void FormControls::forEachMarkedOfGroup(lxb_dom_node_t* pRadio, Fn fn) const {
  const std::string_view name = AttributeOf(pRadio, "name");
  if (name.empty()) {
    return;
  }
  lxb_dom_node_t* pForm = FormOrRootOf(pRadio);
  WalkDescendants(pForm, [&](lxb_dom_node_t* pNode) {
    return !IsRadio(pNode) || AttributeOf(pNode, "name") != name || !isMarked(pNode, "checked") ||
           FormOrRootOf(pNode) != pForm || fn(pNode);
  });
}

bool FormControls::unmark(const lxb_dom_node_t* pElement) {
  const State* pState = find(pElement);
  const bool chosen = pState != nullptr && (pState->choice == Choice::On || pState->choice == Choice::Off);
  return setChoice(pElement, chosen ? Choice::Off : Choice::Displaced);
}

bool FormControls::uncheckOthers(lxb_dom_node_t* pRadio) {
  bool done = true;
  forEachMarkedOfGroup(pRadio, [&](const lxb_dom_node_t* pOther) {
    done = pOther == pRadio || unmark(pOther);
    return done;
  });
  return done;
}

bool FormControls::isChecked(lxb_dom_node_t* pInput) const noexcept {
  if (!isMarked(pInput, "checked")) {
    return false;
  }
  const lxb_dom_node_t* pLast = pInput;
  if (IsRadio(pInput)) {
    forEachMarkedOfGroup(pInput, [&pLast](const lxb_dom_node_t* pRadio) {
      pLast = pRadio;
      return true;
    });
  }
  return pLast == pInput;
}

bool FormControls::setChecked(lxb_dom_node_t* pInput, bool checked) {
  if (checked && IsRadio(pInput) && !uncheckOthers(pInput)) {
    return false;
  }
  return setChoice(pInput, checked ? Choice::On : Choice::Off);
}

// HTML "selectedness setting algorithm": the last one marked as selected, else the first enabled one of a drop-down
// list, unless a script unselected them all.
lxb_dom_node_t* FormControls::selectedOption(lxb_dom_node_t* pSelect) const noexcept {
  lxb_dom_node_t* pSelected = nullptr;
  lxb_dom_node_t* pFirstEnabled = nullptr;
  ForEachOption(pSelect, [&](lxb_dom_node_t* pOption) {
    if (isMarkedSelected(pOption)) {
      pSelected = pOption;
    } else if (pFirstEnabled == nullptr && !IsDisabledOption(pOption)) {
      pFirstEnabled = pOption;
    }
    return true;
  });
  if (pSelected != nullptr || !IsDropDown(pSelect)) {
    return pSelected;
  }
  const State* pState = find(pSelect);
  return pState != nullptr && pState->noneSelected ? nullptr : pFirstEnabled;
}

lxb_dom_node_t* FormControls::firstSelected(lxb_dom_node_t* pSelect) const noexcept {
  lxb_dom_node_t* pFirst = nullptr;
  forEachSelected(pSelect, [&pFirst](lxb_dom_node_t* pOption) {
    pFirst = pOption;
    return false;
  });
  return pFirst;
}

bool FormControls::isSelected(lxb_dom_node_t* pOption) const noexcept {
  lxb_dom_node_t* pSelect = SelectOf(pOption);
  return pSelect == nullptr || IsMultiple(pSelect) ? isMarkedSelected(pOption) : selectedOption(pSelect) == pOption;
}

bool FormControls::setSelected(lxb_dom_node_t* pOption, bool selected) {
  lxb_dom_node_t* pSelect = SelectOf(pOption);
  return selected && pSelect != nullptr && !IsMultiple(pSelect)
             ? selectOnly(pSelect, pOption)
             : setChoice(pOption, selected ? Choice::On : Choice::Off);
}

bool FormControls::setNoneSelected(const lxb_dom_node_t* pSelect, bool noneSelected) {
  if (!noneSelected && find(pSelect) == nullptr) {
    return true;
  }
  State* pState = state(pSelect, 0);
  if (pState == nullptr) {
    return false;
  }
  pState->noneSelected = noneSelected;
  return true;
}

void FormControls::selectAgain(const lxb_dom_node_t* pParent) noexcept {
  const auto it = _states.find(IsHtmlTag<LXB_TAG_OPTGROUP>(pParent) ? pParent->parent : pParent);
  if (it != _states.end()) {
    it->second.noneSelected = false;
  }
}

bool FormControls::unselectOthers(lxb_dom_node_t* pSelect, const lxb_dom_node_t* pOption) {
  bool done = true;
  ForEachOption(pSelect, [&](lxb_dom_node_t* pOther) {
    done = pOther == pOption || !isMarkedSelected(pOther) || unmark(pOther);
    return done;
  });
  return done;
}

bool FormControls::selectOnly(lxb_dom_node_t* pSelect, lxb_dom_node_t* pOption) {
  return setNoneSelected(pSelect, pOption == nullptr) && unselectOthers(pSelect, pOption) &&
         (pOption == nullptr || setChoice(pOption, Choice::On));
}

bool FormControls::followAttribute(const lxb_dom_node_t* pElement) noexcept {
  const auto it = _states.find(pElement);
  if (it == _states.end()) {
    return true;
  }
  Choice& choice = it->second.choice;
  if (choice == Choice::On || choice == Choice::Off) {
    return false;
  }
  choice = Choice::Default;
  return true;
}

bool FormControls::optionMarked(const lxb_dom_node_t* pOption) {
  lxb_dom_node_t* pSelect = SelectOf(pOption);
  return pSelect == nullptr || IsMultiple(pSelect) ||
         (setNoneSelected(pSelect, false) && unselectOthers(pSelect, pOption));
}

bool FormControls::attributeAdded(lxb_dom_node_t* pElement, std::string_view name) {
  if (IsHtmlTag<LXB_TAG_INPUT>(pElement)) {
    return !CaseInsensitiveEqual(name, "checked") || !followAttribute(pElement) || !IsRadio(pElement) ||
           uncheckOthers(pElement);
  }
  if (IsHtmlTag<LXB_TAG_OPTION>(pElement)) {
    return !CaseInsensitiveEqual(name, "selected") || !followAttribute(pElement) || optionMarked(pElement);
  }
  return true;
}

bool FormControls::optionsInserted(lxb_dom_node_t* pSelect, lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) {
  bool inserted = false;
  const lxb_dom_node_t* pSelected = nullptr;
  const auto insert = [&](lxb_dom_node_t* pNode) {
    if (IsHtmlTag<LXB_TAG_OPTION>(pNode) && SelectOf(pNode) == pSelect) {
      inserted = true;
      pSelected = isMarkedSelected(pNode) ? pNode : pSelected;
    }
    return true;
  };
  for (lxb_dom_node_t* pNode = pFirst; pNode != pEnd; pNode = pNode->next) {
    insert(pNode);
    WalkDescendants(pNode, insert);
  }
  // One of them is selected by default when the others are not.
  return !inserted || (setNoneSelected(pSelect, false) &&
                       (pSelected == nullptr || IsMultiple(pSelect) || unselectOthers(pSelect, pSelected)));
}

bool FormControls::controlsInserted(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) {
  if (lxb_dom_node_t* pSelect = SelectOf(pFirst)) {
    return optionsInserted(pSelect, pFirst, pEnd);
  }
  CheckedNodes radios;
  const auto add = [&](lxb_dom_node_t* pNode) {
    if (IsRadio(pNode) && isMarked(pNode, "checked")) {
      radios.push_back(pNode);
    }
    return true;
  };
  for (lxb_dom_node_t* pNode = pFirst; pNode != pEnd; pNode = pNode->next) {
    add(pNode);
    WalkDescendants(pNode, add);
  }
  // The last one of a group unchecks the others, also those inserted with it.
  return std::ranges::all_of(radios | std::views::reverse, [this](lxb_dom_node_t* pRadio) {
    return !isMarked(pRadio, "checked") || uncheckOthers(pRadio);
  });
}

void FormControls::cloned(const lxb_dom_node_t* pSource, const lxb_dom_node_t* pCopy) {
  const State* pState = find(pSource);
  if (pState == nullptr) {
    return;
  }
  State copy{{}, pState->hasValue, pState->choice, false};
  copy.value.assign(std::string_view(pState->value));
  _pMemory->charge(kStateMemory + copy.value.size());
  _states.insert_or_assign(pCopy, std::move(copy));
}

void FormControls::AddChecked(lxb_dom_node_t* pScope, const void* pControls, CheckedNodes& nodes) {
  const FormControls& controls = *static_cast<const FormControls*>(pControls);
  const auto add = [&nodes](lxb_dom_node_t* pNode) {
    nodes.push_back(pNode);
    return true;
  };
  const auto visit = [&](lxb_dom_node_t* pNode) {
    if (IsHtmlTag<LXB_TAG_SELECT>(pNode)) {
      controls.forEachSelected(pNode, add);
    } else if (IsHtmlTag<LXB_TAG_OPTION>(pNode)) {
      if (SelectOf(pNode) == nullptr && controls.isMarkedSelected(pNode)) {
        add(pNode);
      }
    } else if ((IsRadio(pNode) || IsInputOfType(pNode, "checkbox")) && controls.isChecked(pNode)) {
      add(pNode);
    }
    return true;
  };
  // An option is selected among those of its select.
  if (lxb_dom_node_t* pSelect = SelectOf(pScope)) {
    pScope = pSelect;
  }
  visit(pScope);
  WalkDescendants(pScope, visit);
}

}  // namespace aeronet::internal
