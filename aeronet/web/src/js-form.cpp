// The bindings of the form controls: inputs, text areas, selects and their options.

#include "js-form.hpp"

#include <lexbor/dom/interfaces/node.h>
#include <lexbor/tag/const.h>
#include <quickjs.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/ascii-whitespace-tokens-iterator.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "form-controls.hpp"
#include "html-node-access.hpp"
#include "js-dom-bindings.hpp"
#include "js-engine.hpp"
#include "page.hpp"

namespace aeronet::internal {

namespace {

// JS_UNDEFINED when 'done', else JS_EXCEPTION with an out of memory error thrown.
JSValue DoneOrOutOfMemory(JSContext* pCtx, bool done) noexcept {
  return done ? JS_UNDEFINED : JS_ThrowOutOfMemory(pCtx);
}

// --- Boolean attributes: multiple, defaultSelected, defaultChecked ---

template <const char* kAttribute>
JSValue GetBooleanAttribute(JSContext* pCtx, lxb_dom_node_t* pElement) {
  return JS_NewBool(pCtx, HasAttributeNamed(pElement, kAttribute));
}

template <const char* kAttribute>
JSValue SetBooleanAttribute(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  if (JS_ToBool(pCtx, value) > 0) {
    return SetAttribute(pCtx, pElement, kAttribute, {});
  }
  RemoveAttribute(pCtx, pElement, kAttribute);
  return JS_UNDEFINED;
}

// --- type ---

constexpr char kType[] = "type";

constexpr std::string_view kInputTypes[]{
    "hidden", "text",  "search",         "tel",    "url",   "email", "password", "date",  "month",
    "week",   "time",  "datetime-local", "number", "range", "color", "checkbox", "radio", "file",
    "submit", "image", "reset",          "button",
};
constexpr std::string_view kButtonTypes[]{"submit", "reset", "button"};

// The keyword of 'types' that 'type' is, ignoring the ASCII case, else 'fallback'.
std::string_view KnownType(std::string_view type, std::span<const std::string_view> types,
                           std::string_view fallback) noexcept {
  const auto it =
      std::ranges::find_if(types, [type](std::string_view known) { return CaseInsensitiveEqual(known, type); });
  return it == types.end() ? fallback : *it;
}

// The type of an input or a button is a known keyword, with a default. The other elements (scripts, links...) reflect
// the attribute.
JSValue GetType(JSContext* pCtx, lxb_dom_node_t* pElement) {
  if (IsHtmlTag<LXB_TAG_SELECT>(pElement)) {
    return NewString(pCtx, HasAttributeNamed(pElement, "multiple") ? "select-multiple" : "select-one");
  }
  if (IsHtmlTag<LXB_TAG_TEXTAREA>(pElement)) {
    return NewString(pCtx, "textarea");
  }
  const std::string_view type = AttributeOf(pElement, kType);
  if (IsHtmlTag<LXB_TAG_INPUT>(pElement)) {
    return NewString(pCtx, KnownType(type, kInputTypes, "text"));
  }
  if (IsHtmlTag<LXB_TAG_BUTTON>(pElement)) {
    return NewString(pCtx, KnownType(type, kButtonTypes, "submit"));
  }
  return NewString(pCtx, type);
}

JSValue SetType(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  const JsString type(pCtx, value);
  return type.failed() ? JS_EXCEPTION : SetAttribute(pCtx, pElement, kType, type.view());
}

// --- Options of a <select> ---

// The end of a setter of the checked state of some controls, 'done' or out of memory: a selector can read it
// (:checked).
JSValue ChoiceChanged(JSContext* pCtx, bool done) noexcept {
  Page::Of(pCtx).touchDom();
  return DoneOrOutOfMemory(pCtx, done);
}

constexpr char kMultiple[] = "multiple";

// A <select> that becomes multiple or single keeps its first selected option alone, as in browsers.
JSValue SetMultiple(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  FormControls& controls = Page::Of(pCtx).formControls();
  const bool changed = (JS_ToBool(pCtx, value) > 0) != HasAttributeNamed(pElement, kMultiple);
  lxb_dom_node_t* pOption = changed && IsHtmlTag<LXB_TAG_SELECT>(pElement) ? controls.firstSelected(pElement) : nullptr;
  if (JS_IsException(SetBooleanAttribute<kMultiple>(pCtx, pElement, value))) {
    return JS_EXCEPTION;
  }
  return DoneOrOutOfMemory(pCtx, pOption == nullptr || controls.selectOnly(pElement, pOption));
}

JSValue GetOptions(JSContext* pCtx, lxb_dom_node_t* pSelect) {
  Page& page = Page::Of(pCtx);
  JsArray options(pCtx);
  ForEachOption(pSelect, [&](lxb_dom_node_t* pOption) { return options.push(page.wrap(pOption)); });
  return options.release();
}

JSValue GetSelectedOptions(JSContext* pCtx, lxb_dom_node_t* pSelect) {
  Page& page = Page::Of(pCtx);
  JsArray options(pCtx);
  page.formControls().forEachSelected(pSelect,
                                      [&](lxb_dom_node_t* pOption) { return options.push(page.wrap(pOption)); });
  return options.release();
}

JSValue GetSelectedIndex(JSContext* pCtx, lxb_dom_node_t* pSelect) {
  const lxb_dom_node_t* pSelected = Page::Of(pCtx).formControls().firstSelected(pSelect);
  int32_t index = -1;
  if (pSelected != nullptr) {
    ForEachOption(pSelect, [&index, pSelected](const lxb_dom_node_t* pOption) {
      ++index;
      return pOption != pSelected;
    });
  }
  return JS_NewInt32(pCtx, index);
}

JSValue SetSelectedIndex(JSContext* pCtx, lxb_dom_node_t* pSelect, JSValueConst value) {
  int32_t index = 0;
  if (JS_ToInt32(pCtx, &index, value) < 0) {
    return JS_EXCEPTION;
  }
  lxb_dom_node_t* pSelected = nullptr;
  ForEachOption(pSelect, [&index, &pSelected](lxb_dom_node_t* pOption) {
    if (index == 0) {
      pSelected = pOption;
    }
    return index-- > 0;
  });
  return ChoiceChanged(pCtx, Page::Of(pCtx).formControls().selectOnly(pSelect, pSelected));
}

JSValue GetSelected(JSContext* pCtx, lxb_dom_node_t* pOption) {
  return JS_NewBool(pCtx, Page::Of(pCtx).formControls().isSelected(pOption));
}

JSValue SetSelected(JSContext* pCtx, lxb_dom_node_t* pOption, JSValueConst value) {
  return ChoiceChanged(pCtx, Page::Of(pCtx).formControls().setSelected(pOption, JS_ToBool(pCtx, value) > 0));
}

// --- checked ---

JSValue GetChecked(JSContext* pCtx, lxb_dom_node_t* pInput) {
  return JS_NewBool(pCtx, Page::Of(pCtx).formControls().isChecked(pInput));
}

JSValue SetChecked(JSContext* pCtx, lxb_dom_node_t* pInput, JSValueConst value) {
  return ChoiceChanged(pCtx, Page::Of(pCtx).formControls().setChecked(pInput, JS_ToBool(pCtx, value) > 0));
}

// --- value ---

constexpr char kValue[] = "value";

// How the value of an input relates to its attribute (HTML "value" IDL attribute modes).
enum class ValueMode : uint8_t {
  Value,      // apart from the attribute, its default
  Default,    // the attribute
  DefaultOn,  // the attribute, "on" without it
  Filename,   // the name of the selected file: none
};

ValueMode ValueModeOf(lxb_dom_node_t* pInput) noexcept {
  struct TypeMode {
    std::string_view type;
    ValueMode mode;
  };
  static constexpr TypeMode kModes[]{
      {"hidden", ValueMode::Default},  {"submit", ValueMode::Default}, {"button", ValueMode::Default},
      {"reset", ValueMode::Default},   {"image", ValueMode::Default},  {"checkbox", ValueMode::DefaultOn},
      {"radio", ValueMode::DefaultOn}, {"file", ValueMode::Filename},
  };
  const std::string_view type = AttributeOf(pInput, kType);
  for (const TypeMode& typeMode : kModes) {
    if (CaseInsensitiveEqual(type, typeMode.type)) {
      return typeMode.mode;
    }
  }
  return ValueMode::Value;
}

// The value of pOption: its attribute, else its text without the extra whitespace. Valid until the next call.
std::string_view OptionValue(Page& page, lxb_dom_node_t* pOption) {
  if (HasAttributeNamed(pOption, kValue)) {
    return AttributeOf(pOption, kValue);
  }
  const std::string_view text = HtmlNodeAccess::Element(pOption).textContent(page.htmlBuffer());
  RawChars& value = page.textBuffer();
  value.clear();
  value.ensureAvailableCapacity(text.size());
  for (AsciiWhitespaceTokensIterator it(text); it.hasNext();) {
    if (!value.empty()) {
      value.unchecked_push_back(' ');
    }
    value.unchecked_append(it.next());
  }
  return value;
}

JSValue GetInputValue(JSContext* pCtx, lxb_dom_node_t* pInput) {
  const ValueMode mode = ValueModeOf(pInput);
  if (mode == ValueMode::Filename) {
    return NewString(pCtx, {});
  }
  if (mode == ValueMode::Value) {
    const RawChars32* pValue = Page::Of(pCtx).formControls().value(pInput);
    if (pValue != nullptr) {
      return NewString(pCtx, *pValue);
    }
  } else if (mode == ValueMode::DefaultOn && !HasAttributeNamed(pInput, kValue)) {
    return NewString(pCtx, "on");
  }
  return NewString(pCtx, AttributeOf(pInput, kValue));
}

JSValue GetValue(JSContext* pCtx, lxb_dom_node_t* pElement) {
  Page& page = Page::Of(pCtx);
  switch (pElement->local_name) {
    case LXB_TAG_INPUT:
      return GetInputValue(pCtx, pElement);
    case LXB_TAG_TEXTAREA: {
      const RawChars32* pValue = page.formControls().value(pElement);
      return pValue != nullptr ? NewString(pCtx, *pValue) : GetTextContent(pCtx, pElement);
    }
    case LXB_TAG_SELECT: {
      lxb_dom_node_t* pOption = page.formControls().firstSelected(pElement);
      return NewString(pCtx, pOption == nullptr ? std::string_view{} : OptionValue(page, pOption));
    }
    case LXB_TAG_OPTION:
      return NewString(pCtx, OptionValue(page, pElement));
    default:
      return NewString(pCtx, AttributeOf(pElement, kValue));
  }
}

JSValue SetValueText(JSContext* pCtx, lxb_dom_node_t* pControl, JSValueConst value) {
  const NullableString text(pCtx, value);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  if (pControl->local_name == LXB_TAG_INPUT) {
    const ValueMode mode = ValueModeOf(pControl);
    if (mode == ValueMode::Filename) {
      return text.view().empty()
                 ? JS_UNDEFINED
                 : JS_ThrowDOMException(pCtx, "InvalidStateError", "The value of a file input can only be emptied");
    }
    if (mode != ValueMode::Value) {
      return SetAttribute(pCtx, pControl, kValue, text.view());
    }
  }
  return DoneOrOutOfMemory(pCtx, Page::Of(pCtx).formControls().setValue(pControl, text.view()));
}

// Selects the first option of pSelect whose value is 'value', none without one.
JSValue SelectValue(JSContext* pCtx, lxb_dom_node_t* pSelect, std::string_view value) {
  Page& page = Page::Of(pCtx);
  lxb_dom_node_t* pSelected = nullptr;
  ForEachOption(pSelect, [&](lxb_dom_node_t* pOption) {
    if (OptionValue(page, pOption) == value) {
      pSelected = pOption;
    }
    return pSelected == nullptr;
  });
  return ChoiceChanged(pCtx, page.formControls().selectOnly(pSelect, pSelected));
}

JSValue SetValue(JSContext* pCtx, lxb_dom_node_t* pElement, JSValueConst value) {
  if (IsHtmlTag<LXB_TAG_INPUT, LXB_TAG_TEXTAREA>(pElement)) {
    return SetValueText(pCtx, pElement, value);
  }
  const JsString text(pCtx, value);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  return IsHtmlTag<LXB_TAG_SELECT>(pElement) ? SelectValue(pCtx, pElement, text.view())
                                             : SetAttribute(pCtx, pElement, kValue, text.view());
}

// defaultValue: the attribute of an input, the text of a text area.
JSValue GetDefaultValue(JSContext* pCtx, lxb_dom_node_t* pControl) {
  return pControl->local_name == LXB_TAG_INPUT ? NewString(pCtx, AttributeOf(pControl, kValue))
                                               : GetTextContent(pCtx, pControl);
}

JSValue SetDefaultValue(JSContext* pCtx, lxb_dom_node_t* pControl, JSValueConst value) {
  if (pControl->local_name != LXB_TAG_INPUT) {
    return SetTextContent(pCtx, pControl, value);
  }
  const JsString text(pCtx, value);
  return text.failed() ? JS_EXCEPTION : SetAttribute(pCtx, pControl, kValue, text.view());
}

constexpr char kCheckedName[] = "checked";
constexpr char kDefaultCheckedName[] = "defaultChecked";
constexpr char kDefaultSelectedName[] = "defaultSelected";
constexpr char kDefaultValueName[] = "defaultValue";
constexpr char kOptionsName[] = "options";
constexpr char kSelectedName[] = "selected";
constexpr char kSelectedIndexName[] = "selectedIndex";
constexpr char kSelectedOptionsName[] = "selectedOptions";

constexpr HasMemberFn kIsInput = IsHtmlTag<LXB_TAG_INPUT>;
constexpr HasMemberFn kIsOption = IsHtmlTag<LXB_TAG_OPTION>;
constexpr HasMemberFn kIsSelect = IsHtmlTag<LXB_TAG_SELECT>;

// The elements with a value: those other than the controls reflect their attribute.
constexpr HasMemberFn kHasValue =
    IsHtmlTag<LXB_TAG_BUTTON, LXB_TAG_DATA, LXB_TAG_INPUT, LXB_TAG_LI, LXB_TAG_METER, LXB_TAG_OPTION, LXB_TAG_OUTPUT,
              LXB_TAG_PARAM, LXB_TAG_PROGRESS, LXB_TAG_SELECT, LXB_TAG_TEXTAREA>;

}  // namespace

constexpr JSCFunctionListEntry kFormControlFunctions[kNbFormControlFunctions]{
    Accessor<On::Element, GetType, SetType>(kType),
    TagAccessor<kHasValue, GetValue, SetValue, kValue>(),
    TagAccessor<kIsInput, GetChecked, SetChecked, kCheckedName>(),
    TagAccessor<kIsInput, GetBooleanAttribute<kCheckedName>, SetBooleanAttribute<kCheckedName>, kDefaultCheckedName>(),
    TagAccessor<IsHtmlTag<LXB_TAG_INPUT, LXB_TAG_TEXTAREA>, GetDefaultValue, SetDefaultValue, kDefaultValueName>(),
    TagAccessor<IsHtmlTag<LXB_TAG_INPUT, LXB_TAG_SELECT>, GetBooleanAttribute<kMultiple>, SetMultiple, kMultiple>(),
    TagAccessor<kIsSelect, GetOptions, IgnoreValue, kOptionsName>(),
    TagAccessor<kIsSelect, GetSelectedIndex, SetSelectedIndex, kSelectedIndexName>(),
    TagAccessor<kIsSelect, GetSelectedOptions, IgnoreValue, kSelectedOptionsName>(),
    TagAccessor<kIsOption, GetSelected, SetSelected, kSelectedName>(),
    TagAccessor<kIsOption, GetBooleanAttribute<kSelectedName>, SetBooleanAttribute<kSelectedName>,
                kDefaultSelectedName>(),
};

}  // namespace aeronet::internal
