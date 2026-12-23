#pragma once

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/hash-map.hpp"
#include "aeronet/raw-chars.hpp"
#include "html-node-ops.hpp"
#include "js-dom-bindings.hpp"
#include "memory-budget.hpp"

namespace aeronet::internal {

// Calls fn(lxb_dom_node_t*) for each option of the <select> pSelect, its children and those of its <optgroup> children,
// until it returns false.
template <class Fn>
void ForEachOption(lxb_dom_node_t* pSelect, Fn fn) {
  for (lxb_dom_node_t* pChild = pSelect->first_child; pChild != nullptr; pChild = pChild->next) {
    if (IsHtmlTag<LXB_TAG_OPTION>(pChild)) {
      if (!fn(pChild)) {
        return;
      }
    } else if (IsHtmlTag<LXB_TAG_OPTGROUP>(pChild)) {
      for (lxb_dom_node_t* pOption = pChild->first_child; pOption != nullptr; pOption = pOption->next) {
        if (IsHtmlTag<LXB_TAG_OPTION>(pOption) && !fn(pOption)) {
          return;
        }
      }
    }
  }
}

// The state of the form controls of a page that scripts changed, apart from the attributes as in HTML (which only give
// the state a control starts with): the value of the inputs and text areas, the checked inputs, the selected options.
// A control without state follows its attributes. Its native memory is counted in the budget of the page.
// The setters return false when the page cannot hold the state.
class FormControls {
 public:
  explicit FormControls(MemoryBudget& memory) noexcept : _pMemory(&memory) {}

  // Whether no control has a state: cloneNode() reports the copies to cloned() only otherwise.
  [[nodiscard]] bool empty() const noexcept { return _states.empty(); }

  // --- Inputs and text areas ---

  // The value that scripts gave to pControl (HTML "dirty value"), null when it follows its attribute or text. Valid
  // until the next change of a state.
  [[nodiscard]] const RawChars32* value(const lxb_dom_node_t* pControl) const noexcept;

  [[nodiscard]] bool setValue(const lxb_dom_node_t* pControl, std::string_view value);

  // Whether pInput is checked: of the radio buttons of a group, the last one marked.
  [[nodiscard]] bool isChecked(lxb_dom_node_t* pInput) const noexcept;

  // A checked radio button unchecks the others of its group.
  [[nodiscard]] bool setChecked(lxb_dom_node_t* pInput, bool checked);

  // --- Options ---

  // The first selected option of pSelect, null if none.
  [[nodiscard]] lxb_dom_node_t* firstSelected(lxb_dom_node_t* pSelect) const noexcept;

  // Calls fn(lxb_dom_node_t*) for each selected option of pSelect, until it returns false.
  template <class Fn>
  void forEachSelected(lxb_dom_node_t* pSelect, Fn fn) const {
    if (IsMultiple(pSelect)) {
      ForEachOption(pSelect, [&](lxb_dom_node_t* pOption) { return !isMarkedSelected(pOption) || fn(pOption); });
    } else if (lxb_dom_node_t* pOption = selectedOption(pSelect)) {
      fn(pOption);
    }
  }

  [[nodiscard]] bool isSelected(lxb_dom_node_t* pOption) const noexcept;

  // An option selected in a <select> without 'multiple' unselects the others.
  [[nodiscard]] bool setSelected(lxb_dom_node_t* pOption, bool selected);

  // Selects pOption alone among the options of pSelect, none of them when null.
  [[nodiscard]] bool selectOnly(lxb_dom_node_t* pSelect, lxb_dom_node_t* pOption);

  // --- Changes of the tree ---

  // A script inserted the nodes from pFirst to pEnd (excluded, null for after the last one), siblings: the options and
  // the radio buttons selected among them unselect the others.
  [[nodiscard]] bool inserted(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd) {
    return pFirst == pEnd || controlsInserted(pFirst, pEnd);
  }

  // A script added the attribute 'name' to pElement: when it checks a radio button or selects an option that no script
  // chose, the others are unmarked.
  [[nodiscard]] bool attributeAdded(lxb_dom_node_t* pElement, std::string_view name);

  // A script removes pNode: a <select> that loses an option has its default selection back when none was selected.
  void removing(const lxb_dom_node_t* pNode) noexcept {
    if (IsHtmlTag<LXB_TAG_OPTION, LXB_TAG_OPTGROUP>(pNode)) {
      removingChildren(pNode->parent);
    }
  }

  // The same for all the children of pParent.
  void removingChildren(const lxb_dom_node_t* pParent) noexcept {
    if (!empty()) {
      selectAgain(pParent);
    }
  }

  // pCopy is a copy of pSource, an input or a text area: it has its state (HTML "cloning steps"), counted also beyond
  // the budget.
  void cloned(const lxb_dom_node_t* pSource, const lxb_dom_node_t* pCopy);

  // What :checked matches (see VisitMatches()), while this object lives.
  [[nodiscard]] CheckedControls checkedControls() const noexcept { return {&AddChecked, this}; }

 private:
  // Displaced: unmarked by another one of its group or list without a choice of a script, so that adding its attribute
  // marks it again.
  enum class Choice : uint8_t { Default, Off, On, Displaced };

  struct State {
    RawChars32 value;     // the text of an input or a text area, when hasValue
    bool hasValue{};      // HTML "dirty value flag"
    Choice choice{};      // the checkedness of an input, the selectedness of an option
    bool noneSelected{};  // of a <select>: a script unselected its options (selectedIndex = -1)
  };

  // An estimate of the memory of a state in the map, without its value.
  static constexpr std::size_t kStateMemory = 2U * (sizeof(void*) + sizeof(State));

  static bool IsMultiple(lxb_dom_node_t* pSelect) noexcept;

  static void AddChecked(lxb_dom_node_t* pScope, const void* pControls, CheckedNodes& nodes);

  [[nodiscard]] const State* find(const lxb_dom_node_t* pElement) const noexcept;

  // The state of pElement, created if needed. Null when the page cannot hold it with 'growth' more bytes, counted
  // otherwise.
  State* state(const lxb_dom_node_t* pElement, std::size_t growth);

  // Whether a script chose pElement, or its attribute 'name' does and no script unchose it.
  [[nodiscard]] bool isMarked(lxb_dom_node_t* pElement, std::string_view name) const noexcept;

  [[nodiscard]] bool isMarkedSelected(lxb_dom_node_t* pOption) const noexcept { return isMarked(pOption, "selected"); }

  [[nodiscard]] bool setChoice(const lxb_dom_node_t* pElement, Choice choice);

  // Calls fn(lxb_dom_node_t*) for each radio button of the group of pRadio marked as checked, in tree order, until it
  // returns false.
  template <class Fn>
  void forEachMarkedOfGroup(lxb_dom_node_t* pRadio, Fn fn) const;

  // The attribute that marks pElement was added: it follows it again if another one had displaced it. Returns false
  // when the choice of a script stands.
  [[nodiscard]] bool followAttribute(const lxb_dom_node_t* pElement) noexcept;

  // Unmarks pElement, another one of its group or list being chosen.
  [[nodiscard]] bool unmark(const lxb_dom_node_t* pElement);

  [[nodiscard]] bool uncheckOthers(lxb_dom_node_t* pRadio);

  // The selected option of pSelect, which has no 'multiple' attribute, null if none.
  [[nodiscard]] lxb_dom_node_t* selectedOption(lxb_dom_node_t* pSelect) const noexcept;

  [[nodiscard]] bool setNoneSelected(const lxb_dom_node_t* pSelect, bool noneSelected);

  // The attribute 'selected' of pOption, which follows it, was added: the other options of its list are unselected.
  [[nodiscard]] bool optionMarked(const lxb_dom_node_t* pOption);

  // Forgets that a script unselected the options of pParent, a <select> or one of its <optgroup>.
  void selectAgain(const lxb_dom_node_t* pParent) noexcept;

  // Unselects the options of pSelect other than pOption.
  [[nodiscard]] bool unselectOthers(lxb_dom_node_t* pSelect, const lxb_dom_node_t* pOption);

  [[nodiscard]] bool controlsInserted(lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd);

  [[nodiscard]] bool optionsInserted(lxb_dom_node_t* pSelect, lxb_dom_node_t* pFirst, const lxb_dom_node_t* pEnd);

  HashMap<const lxb_dom_node_t*, State> _states;
  MemoryBudget* _pMemory;
};

}  // namespace aeronet::internal
