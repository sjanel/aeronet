// The form controls of a page, through WebPage::evaluate(): the options of the selects, the checked inputs, the values
// apart from the attributes, and their memory.
#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-client.hpp"
#include "aeronet/web-page.hpp"
#include "web-test-util.hpp"

namespace aeronet {
namespace {

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TestServer gServer = test::MakePageServer();
const test::ResetBeforeEachTest resetServer(gServer);

constexpr std::string_view kPage =
    "<!DOCTYPE html><html><body><form id=\"form\">"
    "<select id=\"size\"><option value=\"s\">Small</option><optgroup label=\"Others\"><option>  Extra \n large "
    "</option>"
    "<option value=\"m\">Medium</option></optgroup></select>"
    "<select id=\"tags\" multiple><option selected>a</option><option>b</option><option selected>c</option></select>"
    "<input id=\"text\" value=\"first\"><input id=\"box\" type=\"checkbox\" checked>"
    "<input id=\"r1\" type=\"radio\" name=\"r\" checked><input id=\"r2\" type=\"RADIO\" name=\"r\" value=\"two\">"
    "<textarea id=\"area\">some\ntext</textarea></form>"
    "<input id=\"outside\" type=\"radio\" name=\"r\" checked>"
    "<div id=\"div\"></div></body></html>";

class WebFormTest : public test::PageTest {
 protected:
  WebFormTest() : PageTest(test::PageUrl(gServer, kPage)) {
    eval(
        "const byId = id => document.getElementById(id);"
        "const size = byId('size'), tags = byId('tags'), text = byId('text'), area = byId('area');"
        "const state = select => [select.selectedIndex, select.value, select.selectedOptions.map(o => o.value)]; 0");
  }
};

TEST_F(WebFormTest, OptionsOfASelect) {
  EXPECT_EQ(eval("[size.options.length, size.options.map(o => o.value), size.options[1] === size.options[1]]"),
            R"([3,["s","Extra large","m"],true])");
  EXPECT_EQ(eval("[size.type, size.multiple, tags.type, tags.multiple]"),
            R"(["select-one",false,"select-multiple",true])");
  // Read-only.
  EXPECT_EQ(eval("size.options = []; size.selectedOptions = []; size.options.length"), "3");
  // Only the options of the select and of its groups.
  EXPECT_EQ(eval("const odd = document.createElement('select'); odd.append(document.createElement('div'), 'text',"
                 "document.createElement('option')); odd.firstChild.append(document.createElement('option'));"
                 "odd.options.length"),
            "1");
  EXPECT_EQ(eval("state(document.createElement('select'))"), R"([-1,"",[]])");
}

TEST_F(WebFormTest, SelectionOfADropDown) {
  // The first enabled option, without one marked.
  EXPECT_EQ(eval("state(size)"), R"([0,"s",["s"]])");
  EXPECT_EQ(eval("size.options[0].disabled = true; state(size)"), R"([1,"Extra large",["Extra large"]])");
  EXPECT_EQ(eval("size.querySelector('optgroup').setAttribute('disabled', ''); state(size)"), R"([-1,"",[]])");
  EXPECT_EQ(eval("size.options[0].disabled = false; size.options.map(o => o.selected)"), "[true,false,false]");

  // One option at a time, whatever selects it, and the attributes do not change.
  EXPECT_EQ(eval("size.options[2].selected = true; [state(size), size.options.map(o => o.selected)]"),
            R"([[2,"m",["m"]],[false,false,true]])");
  EXPECT_EQ(eval("size.selectedIndex = 1; state(size)"), R"([1,"Extra large",["Extra large"]])");
  EXPECT_EQ(eval("size.value = 's'; state(size)"), R"([0,"s",["s"]])");
  EXPECT_EQ(eval("size.querySelectorAll('[selected]').length"), "0");

  // None: an invalid index or value, until an option is selected.
  for (const std::string_view unselect : {"size.selectedIndex = -1", "size.selectedIndex = 3", "size.value = 'none'"}) {
    EXPECT_EQ(eval(std::string(unselect) + "; state(size)"), R"([-1,"",[]])") << unselect;
    EXPECT_EQ(eval("size.options[2].selected = true; state(size)"), R"([2,"m",["m"]])");
  }
  // An unselected option gives way to the first one.
  EXPECT_EQ(eval("size.options[2].selected = false; state(size)"), R"([0,"s",["s"]])");

  EXPECT_EQ(errorName("size.selectedIndex = Symbol()"), R"("TypeError")");
  EXPECT_EQ(errorName("size.value = Symbol()"), R"("TypeError")");
}

TEST_F(WebFormTest, SelectionByTheAttributes) {
  // The last one marked, for a script or the HTML that marks several.
  EXPECT_EQ(eval("size.innerHTML = '<option selected>a<option selected>b<option>c'; state(size)"), R"([1,"b",["b"]])");
  EXPECT_EQ(eval("size.options.map(o => o.defaultSelected)"), "[true,true,false]");
  EXPECT_EQ(eval("size.options[2].defaultSelected = true; state(size)"), R"([2,"c",["c"]])");
  EXPECT_EQ(eval("size.options[2].defaultSelected = false; [size.innerHTML, state(size)]"),
            R"(["<option selected=\"\">a</option><option selected=\"\">b</option><option>c</option>",[0,"a",["a"]]])");
  // One inserted is selected instead of those marked before and after it.
  EXPECT_EQ(eval("{ const marked = document.createElement('option'); marked.text = 'd'; marked.defaultSelected = true;"
                 "size.options[1].before(marked); const inserted = state(size); marked.remove(); "
                 "[inserted, state(size)] }"),
            R"([[1,"d",["d"]],[0,"a",["a"]]])");
  // A script that selects one unselects those marked.
  EXPECT_EQ(eval("size.options[0].selected = true; size.options.map(o => o.selected)"), "[true,false,false]");
  // A list that shows several options has none selected by default.
  EXPECT_EQ(eval("size.innerHTML = '<option>a<option>b'; size.setAttribute('size', '4'); state(size)"),
            R"([-1,"",[]])");
  EXPECT_EQ(eval("size.setAttribute('size', '1'); state(size)"), R"([0,"a",["a"]])");
}

TEST_F(WebFormTest, MultipleSelection) {
  EXPECT_EQ(eval("state(tags)"), R"([0,"a",["a","c"]])");
  EXPECT_EQ(eval("tags.options[1].selected = true; tags.options[0].selected = false; state(tags)"),
            R"([1,"b",["b","c"]])");
  EXPECT_EQ(eval("tags.options.map(o => o.selected)"), "[false,true,true]");
  EXPECT_EQ(eval("tags.value = 'a'; state(tags)"), R"([0,"a",["a"]])");
  EXPECT_EQ(eval("tags.selectedIndex = -1; state(tags)"), R"([-1,"",[]])");
  EXPECT_EQ(eval("tags.multiple = false; [tags.hasAttribute('multiple'), tags.type]"), R"([false,"select-one"])");
  EXPECT_EQ(eval("tags.multiple = true; tags.getAttribute('multiple')"), R"("")");
}

TEST_F(WebFormTest, SelectionInTheGroups) {
  EXPECT_EQ(eval("const list = document.createElement('select'); list.innerHTML = '<optgroup><option>a<option>b"
                 "</optgroup><p></p><optgroup><option>c<option>d</optgroup><option>e'; const states = [];"
                 "const add = () => states.push(list.selectedIndex + list.value); add(); list.value = 'd'; add();"
                 "list.selectedIndex = 1; add(); list.options[2].selected = true; add(); list.value = 'e'; add();"
                 "list.multiple = true; list.options[0].selected = true; add();"
                 "[states, Array.from(list.selectedOptions, option => option.value)]"),
            R"([["0a","3d","1b","2c","4e","0a"],["a","e"]])");
}

TEST_F(WebFormTest, OptionWithoutSelect) {
  EXPECT_EQ(
      eval("const option = document.createElement('option'); const alone = [option.selected];"
           "option.selected = true; alone.push(option.selected); option.selected = 0; alone.push(option.selected);"
           "document.createElement('optgroup').append(option); option.defaultSelected = true;"
           "alone.push(option.selected); alone"),
      "[false,true,false,false]");
  EXPECT_EQ(eval("option.value = 'v'; option.textContent = 't'; [option.value, option.text, option.outerHTML]"),
            R"(["v","t","<option selected=\"\" value=\"v\">t</option>"])");
}

TEST_F(WebFormTest, ValueOfATextInput) {
  // Apart from the attribute, its default.
  EXPECT_EQ(eval("text.value = 'typed'; [text.value, text.defaultValue, text.getAttribute('value')]"),
            R"(["typed","first","first"])");
  EXPECT_EQ(eval("text.defaultValue = 'second'; [text.value, text.getAttribute('value')]"), R"(["typed","second"])");
  EXPECT_EQ(eval("text.value = 'longer than before'; text.value = 'x'; text.value"), R"("x")");
  EXPECT_EQ(eval("text.value = null; [text.value, text.defaultValue]"), R"(["","second"])");
  // An input that no script changed follows its attribute.
  EXPECT_EQ(eval("const input = document.createElement('input'); const values = [input.value, input.type];"
                 "input.setAttribute('value', 'v'); values.push(input.value); values"),
            R"(["","text","v"])");
  EXPECT_EQ(errorName("text.value = Symbol()"), R"("TypeError")");
  EXPECT_EQ(errorName("text.defaultValue = Symbol()"), R"("TypeError")");
}

TEST_F(WebFormTest, ValueOfTheOtherInputs) {
  // The attribute itself.
  for (const std::string_view type : {"hidden", "submit", "button", "reset", "image"}) {
    EXPECT_EQ(eval("{ const input = document.createElement('input'); input.type = '" + std::string(type) +
                   "'; const before = input.value; input.value = 'v'; [before, input.outerHTML] }"),
              "[\"\",\"<input type=\\\"" + std::string(type) + "\\\" value=\\\"v\\\">\"]");
  }
  EXPECT_EQ(eval("[byId('box').value, byId('r1').value, byId('r2').value]"), R"(["on","on","two"])");
  EXPECT_EQ(eval("byId('box').value = 'v'; byId('box').getAttribute('value')"), R"("v")");
  // No file is ever selected.
  EXPECT_EQ(eval("const file = document.createElement('input'); file.type = 'file'; file.setAttribute('value', 'f');"
                 "file.value = ''; file.value"),
            R"("")");
  EXPECT_EQ(errorName("file.value = 'name'"), R"("InvalidStateError")");
}

TEST_F(WebFormTest, TextArea) {
  EXPECT_EQ(eval("[area.value, area.defaultValue, area.type]"), R"(["some\ntext","some\ntext","textarea"])");
  EXPECT_EQ(eval("area.defaultValue = 'other'; [area.value, area.textContent]"), R"(["other","other"])");
  EXPECT_EQ(eval("area.value = 'typed'; area.textContent = 'text'; [area.value, area.defaultValue]"),
            R"(["typed","text"])");
}

TEST_F(WebFormTest, CheckedInputs) {
  EXPECT_EQ(eval("const box = byId('box'); box.checked = false; [box.checked, box.defaultChecked, box.outerHTML]"),
            R"([false,true,"<input id=\"box\" type=\"checkbox\" checked=\"\">"])");
  EXPECT_EQ(eval("box.checked = true; box.defaultChecked = false; [box.checked, box.hasAttribute('checked')]"),
            "[true,false]");
  EXPECT_EQ(eval("text.defaultChecked = true; text.checked"), "true");

  // A checked radio button unchecks those of its name in its form.
  const std::string_view radios = "['r1', 'r2', 'outside'].map(id => byId(id).checked)";
  EXPECT_EQ(eval(radios), "[true,false,true]");
  EXPECT_EQ(eval("byId('r2').checked = true; " + std::string(radios)), "[false,true,true]");
  EXPECT_EQ(eval("byId('r1').checked = true; " + std::string(radios)), "[true,false,true]");
  EXPECT_EQ(eval("byId('outside').checked = false; byId('outside').checked = true; " + std::string(radios)),
            "[true,false,true]");
  EXPECT_EQ(eval("byId('r2').name = ''; byId('r2').checked = true; " + std::string(radios)), "[true,true,true]");
}

// The selectors of the scripts read the state, not the attributes.
TEST_F(WebFormTest, CheckedSelector) {
  eval(
      "const checked = (selector = ':checked', scope = document) => Array.from(scope.querySelectorAll(selector), "
      "element => element.id || element.value); 0");
  EXPECT_EQ(eval("checked()"), R"(["s","a","c","box","r1","outside"])");
  EXPECT_EQ(eval("byId('box').checked = false; byId('r2').checked = true; size.value = 'm'; tags.value = 'b';"
                 "[checked(), checked('input:checked'), checked('option:not(:checked)', size)]"),
            R"([["m","b","r2","outside"],["r2","outside"],["s","Extra large"]])");
  EXPECT_EQ(eval("[byId('r1').matches(':checked'), byId('r2').matches('input:checked'), size.options[2].matches("
                 "':checked'), size.options[0].matches(':checked'), tags.options[1].closest(':checked') ==="
                 "tags.options[1], byId('r2').closest('form:has(> :checked)')?.id]"),
            R"([false,true,true,false,true,"form"])");
  EXPECT_EQ(
      eval("[document.querySelector('[checked]').id, checked('#r2:checked + textarea'), checked(':checked', size),"
           "size.querySelector('optgroup').querySelectorAll(':checked').length]"),
      R"(["box",["area"],["m"],1])");
  // No option of a drop-down list, then none of a list by default, and the option of no list by its state.
  EXPECT_EQ(eval("size.selectedIndex = -1; const none = checked(':checked', size); size.innerHTML = '<option>x';"
                 "const first = checked(':checked', size); size.size = 2; size.setAttribute('size', 2);"
                 "const alone = document.createElement('option'); const before = alone.matches(':checked');"
                 "alone.selected = true; [none, first, checked(':checked', size), before, alone.matches(':checked')]"),
            R"([[],["x"],[],false,true])");
  // The other inputs are never checked, the selector of no control matches nothing.
  EXPECT_EQ(eval("text.checked = true; [text.matches(':checked'), byId('div').matches(':checked'),"
                 "document.createElement('input').matches(':checked')]"),
            "[false,false,false]");
  EXPECT_EQ(errorName("document.querySelector(':checked[')"), R"("SyntaxError")");
}

// A list without selected option has its default one back when options are inserted or removed.
TEST_F(WebFormTest, OptionsChangedInAnUnselectedList) {
  for (const std::string_view insert : {
           "size.innerHTML = '<option>n1</option><option>n2</option>'",
           "size.prepend(option('n1'))",
           "size.options[0].before(option('n1'))",
           "size.replaceChild(option('n1'), size.options[0])",
           "size.replaceChildren(option('n1'), option('n2'))",
           "{ const group = document.createElement('optgroup'); group.append(option('n1')); size.prepend(group); }",
           "{ size.innerHTML = '<optgroup></optgroup>'; size.value = ''; size.firstChild.append(option('n1')); }",
           "{ size.innerHTML = ''; size.insertAdjacentHTML('afterbegin', '<option>n1<option>n2'); }",
       }) {
    EXPECT_EQ(
        eval("{ const option = text => { const ret = document.createElement('option'); ret.text = text; return ret; "
             "}; size.innerHTML = '<option>a<option>b'; size.value = 'zzz'; const before = state(size); " +
             std::string(insert) + "; [before, state(size)] }"),
        R"([[-1,"",[]],[0,"n1",["n1"]]])")
        << insert;
  }
  // Those that stay too.
  for (const std::string_view remove : {
           "size.options[0].remove()",
           "size.firstChild.remove()",
           "size.firstChild.textContent = ''",
           "document.body.append(size.options[0])",
       }) {
    EXPECT_EQ(eval("size.innerHTML = '<optgroup><option>a</optgroup><option>b'; size.value = 'zzz'; " +
                   std::string(remove) + "; state(size)"),
              R"([0,"b",["b"]])")
        << remove;
  }
  // What is not an option changes nothing.
  EXPECT_EQ(eval("size.value = 'zzz'; size.append('text', document.createElement('hr')); size.lastChild.remove();"
                 "state(size)"),
            R"([-1,"",[]])");
  // A list of several keeps its selection.
  EXPECT_EQ(eval("tags.selectedIndex = -1; tags.append(document.createElement('option'));"
                 "tags.insertAdjacentHTML('beforeend', '<option selected>d'); state(tags)"),
            R"([4,"d",["d"]])");
}

// One option of a list is selected at a time, whatever brings the others in.
TEST_F(WebFormTest, SelectedOptionsInserted) {
  eval(
      "const all = select => [state(select), Array.from(select.options, option => option.selected)];"
      "const fill = html => { size.innerHTML = html; size.selectedIndex = size.selectedIndex; };"
      "const selected = text => { const option = document.createElement('option'); option.text = text;"
      "option.selected = true; return option; }; 0");
  EXPECT_EQ(eval("fill('<option selected>a'); size.prepend(selected('o')); all(size)"),
            R"([[0,"o",["o"]],[true,false]])");
  EXPECT_EQ(eval("size.append(selected('p'), selected('q')); all(size)"),
            R"([[3,"q",["q"]],[false,false,false,true]])");
  EXPECT_EQ(eval("size.options[0].before(document.createElement('option')); all(size)[0]"), R"([4,"q",["q"]])");
  EXPECT_EQ(eval("{ const other = document.createElement('select'); other.append(size.options[4]);"
                 "[all(size)[0], all(other)[0]] }"),
            R"([[0,"",[""]],[0,"q",["q"]]])");
  // A copy of a selected option has its attributes only.
  EXPECT_EQ(eval("fill('<option>a<option selected>b'); size.prepend(size.options[1].cloneNode(true)); all(size)"),
            R"([[0,"b",["b"]],[true,false,false]])");
}

// A list that becomes single or multiple keeps its first selected option.
TEST_F(WebFormTest, MultipleChanges) {
  EXPECT_EQ(eval("size.innerHTML = '<option>a<option>b<option>c'; size.multiple = true; state(size)"),
            R"([0,"a",["a"]])");
  EXPECT_EQ(eval("size.options[1].selected = size.options[2].selected = true; size.options[0].selected = false;"
                 "size.multiple = true; const both = state(size); size.multiple = false; [both, state(size),"
                 "size.options.map(o => o.selected)]"),
            R"([[1,"b",["b","c"]],[1,"b",["b"]],[false,true,false]])");
  EXPECT_EQ(eval("size.selectedIndex = -1; size.multiple = true; state(size)"), R"([-1,"",[]])");
  EXPECT_EQ(eval("text.multiple = true; text.outerHTML"), R"("<input id=\"text\" value=\"first\" multiple=\"\">")");
}

// A checked radio button that enters a group unchecks the others.
TEST_F(WebFormTest, RadiosInserted) {
  eval(
      "const radios = html => { const form = document.createElement('form'); form.innerHTML = html; return form; };"
      "const states = form => Array.from(form.querySelectorAll('input'), input => input.checked); 0");
  EXPECT_EQ(eval("const form = radios('<input type=radio name=g>'); form.firstChild.checked = true;"
                 "form.append(form.firstChild.cloneNode()); [states(form), form.querySelectorAll(':checked').length]"),
            "[[false,true],1]");
  EXPECT_EQ(eval("form.insertAdjacentHTML('afterbegin', '<p><input type=radio name=g checked><input type=radio name=h "
                 "checked></p>'); states(form)"),
            "[true,true,false,false]");
  EXPECT_EQ(
      eval("{ const box = document.createElement('div'); box.append(form.lastChild); box.firstChild.checked = true;"
           "const alone = states(form); form.prepend(box); [alone, states(form)] }"),
      "[[true,true,false],[true,false,true,false]]");
  // Marked by the markup only: the last one.
  EXPECT_EQ(eval("{ const form = radios('<input type=radio name=g checked><input type=radio name=g checked>');"
                 "[states(form), form.querySelectorAll(':checked').length] }"),
            "[[false,true],1]");
}

// An attribute added to a radio button or an option unchecks or unselects the others, unless a script chose it.
TEST_F(WebFormTest, AttributesAddedToAGroup) {
  eval(
      "const form = document.createElement('form'); form.innerHTML = '<input type=radio name=g><input type=radio "
      "name=g "
      "checked>'; const [first, last] = form.children; const states = () => [first.checked, last.checked]; 0");
  EXPECT_EQ(eval("first.defaultChecked = true; states()"), "[true,false]");
  // Again in turn: an unchecked one is not left as if a script had chosen.
  EXPECT_EQ(eval("last.removeAttribute('checked'); last.setAttribute('CHECKED', ''); states()"), "[false,true]");
  EXPECT_EQ(eval("first.defaultChecked = false; first.defaultChecked = true; states()"), "[true,false]");
  // The choice of a script stands.
  EXPECT_EQ(eval("first.checked = false; first.defaultChecked = false; first.defaultChecked = true; states()"),
            "[false,false]");
  EXPECT_EQ(eval("last.checked = true; first.checked = true; last.defaultChecked = false;"
                 "last.defaultChecked = true; states()"),
            "[true,false]");
  // The attribute of the other kind of control marks nothing.
  EXPECT_EQ(eval("last.setAttribute('selected', ''); size.options[1].setAttribute('checked', '');"
                 "[...states(), size.selectedIndex]"),
            "[true,false,0]");

  EXPECT_EQ(eval("size.innerHTML = '<option>a<option selected>b'; size.options[0].defaultSelected = true; state(size)"),
            R"([0,"a",["a"]])");
  EXPECT_EQ(eval("size.options[1].removeAttribute('selected'); size.options[1].setAttribute('selected', '');"
                 "state(size)"),
            R"([1,"b",["b"]])");
  // Also when a script unselected them all.
  EXPECT_EQ(eval("size.innerHTML = '<option>a<option>b'; size.selectedIndex = -1;"
                 "size.options[1].defaultSelected = true; state(size)"),
            R"([1,"b",["b"]])");
  EXPECT_EQ(eval("tags.options[1].defaultSelected = true; tags.options.map(o => o.selected)"), "[true,true,true]");
}

// The same for a checked radio button inserted before the checked one of its group, without any script choice.
TEST_F(WebFormTest, CheckedRadioPrepended) {
  EXPECT_EQ(eval("const form = document.createElement('form'); form.innerHTML = '<input type=radio name=g checked>';"
                 "const added = document.createElement('input'); added.type = 'radio'; added.name = 'g';"
                 "added.defaultChecked = true; form.prepend(added); [added.checked, form.lastChild.checked]"),
            "[true,false]");
}

TEST_F(WebFormTest, DisplaySizeOfASelect) {
  eval("size.innerHTML = '<option>a<option>b'; 0");
  for (const std::string_view dropDown : {"", "0", "1", " 1", "1 ", "+1", "01", "1px", "abc", "-1"}) {
    EXPECT_EQ(eval("size.setAttribute('size', '" + std::string(dropDown) + "'); size.value"), R"("a")") << dropDown;
  }
  for (const std::string_view list : {"2", " 4", "+2", "10", "99999999999"}) {
    EXPECT_EQ(eval("size.setAttribute('size', '" + std::string(list) + "'); size.value"), R"("")") << list;
  }
}

// The type of an input or a button is a keyword.
TEST_F(WebFormTest, TypeKeywords) {
  EXPECT_EQ(eval("['Checkbox', 'RADIO', 'Datetime-Local', 'bogus', ''].map(type => { const input ="
                 "document.createElement('input'); input.setAttribute('type', type); return input.type; })"),
            R"(["checkbox","radio","datetime-local","text","text"])");
  EXPECT_EQ(eval("['Reset', 'BUTTON', 'bogus', ''].map(type => { const button = document.createElement('button');"
                 "button.setAttribute('type', type); return button.type; })"),
            R"(["reset","button","submit","submit"])");
  EXPECT_EQ(eval("const link = document.createElement('link'); link.type = 'Text/CSS'; link.type"), R"("Text/CSS")");
}

TEST_F(WebFormTest, ElementsWithoutTheMembers) {
  EXPECT_EQ(
      eval("const div = byId('div'); ['value', 'checked', 'defaultValue', 'defaultChecked', 'multiple', 'options',"
           "'selectedIndex', 'selectedOptions', 'selected', 'defaultSelected'].filter(name => "
           "div[name] !== undefined)"),
      "[]");
  // What a script assigns is a property of the element.
  EXPECT_EQ(eval("const value = {n: 1}; div.value = value; div.options = value; div.selected = value;"
                 "[div.value === value, div.options === value, div.selected === value, div.outerHTML]"),
            R"([true,true,true,"<div id=\"div\"></div>"])");
  EXPECT_EQ(eval("const button = document.createElement('button'); const types = [button.type, div.type];"
                 "button.value = 'v'; button.type = 'reset';"
                 "[...types, button.value, button.outerHTML]"),
            R"(["submit","","v","<button value=\"v\" type=\"reset\"></button>"])");
  EXPECT_EQ(errorName("div.type = Symbol()"), R"("TypeError")");
  EXPECT_EQ(errorName("button.value = Symbol()"), R"("TypeError")");
  EXPECT_EQ(errorName("Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'value').set.call(document, 1)"),
            R"("TypeError")");
}

TEST_F(WebFormTest, CopiesOfTheControls) {
  EXPECT_EQ(eval("text.value = 'typed'; area.value = 'area'; byId('box').checked = false;"
                 "tags.options[1].selected = true; const copy = byId('form').cloneNode(true);"
                 "const of = id => copy.querySelector('#' + id);"
                 "[of('text').value, of('area').value, of('box').checked, of('r1').checked, state(of('tags'))]"),
            R"(["typed","area",false,true,[0,"a",["a","c"]]])");
  // Each has its own state from then on.
  EXPECT_EQ(eval("of('text').value = 'copy'; [text.value, of('text').value]"), R"(["typed","copy"])");
}

// The controls that FillPage() fills.
constexpr std::string_view kFill =
    "const fill = [0, 1].map(() => document.createElement('input')); fill[0].value = 'x'.repeat(5 << 20); 0";

// Gives fill[1] the longest value that 'page' can hold, less than a state is left then. Returns its size.
std::size_t FillPage(WebPage& page) {
  std::size_t held = 0;
  for (std::size_t step = std::size_t{4} << 20U; step != 0; step /= 2) {
    if (page.evaluate("fill[1].value = 'x'.repeat(" + std::to_string(held + step) + "); 0")) {
      held += step;
    }
  }
  return held;
}

// Their state is native memory of the page: the setters fail once it is full (an uncatchable error), nothing changed.
TEST(WebFormMemoryTest, StatesCountInTheMemoryOfThePage) {
  WebClientConfig config;
  config.maxScriptMemory = std::size_t{8} << 20U;
  WebClient client(config);
  WebPage page = test::Navigate(client, test::PageUrl(gServer, kPage));
  test::Eval(page, "const byId = id => document.getElementById(id); const tags = byId('tags'), size = byId('size');" +
                       std::string(kFill));
  const std::size_t held = FillPage(page);
  EXPECT_GT(held, std::size_t{2} << 20U);
  EXPECT_LT(held, std::size_t{3} << 20U);
  EXPECT_EQ(test::Eval(page, "[fill[0].value.length, fill[1].value.length]"), "[5242880," + std::to_string(held) + "]");

  for (const std::string_view change : {
           "byId('text').value = 'typed'",
           "byId('box').checked = false",
           "byId('r2').checked = true",
           "tags.options[1].selected = true",
           "tags.options[0].selected = false",
           "tags.selectedIndex = 1",
           "size.selectedIndex = -1",
           "size.selectedIndex = 2",
           "size.value = 'm'",
           "size.multiple = true",
       }) {
    EXPECT_FALSE(page.evaluate(change)) << change;
  }
  const std::string_view state =
      "[byId('text').value, byId('box').checked, byId('r1').checked, byId('r2').checked,"
      "tags.selectedOptions.map(o => o.value), size.selectedIndex]";
  EXPECT_EQ(test::Eval(page, state), R"(["first",true,true,false,["a","c"],0])");

  // A shorter value gives its memory back.
  EXPECT_EQ(test::Eval(page,
                       "fill[1].value = ''; byId('text').value = 'typed'; byId('r2').checked = true;"
                       "tags.selectedIndex = 1; size.value = 'm'; " +
                           std::string(state)),
            R"(["typed",true,false,true,["b"],2])");
}

// The memory of a value is that of its buffer: emptied, it gives it back, and the copies count too.
TEST(WebFormMemoryTest, BuffersOfTheValues) {
  WebClientConfig config;
  config.maxScriptMemory = std::size_t{32} << 20U;
  WebClient client(config);
  WebPage page = test::Navigate(client, test::PageUrl(gServer, kPage));
  // Twice the budget in all, one at a time.
  EXPECT_EQ(test::Eval(page,
                       "const inputs = []; for (let nb = 0; nb < 16; ++nb) { const input = "
                       "document.createElement('input'); input.value = 'x'.repeat(4 << 20); input.value = 'short';"
                       "inputs.push(input); } inputs.map(input => input.value).join('') === 'short'.repeat(16)"),
            "true");
  // A value that shrinks by less than a half keeps its buffer.
  test::Eval(page, "const big = inputs[0]; big.value = 'x'.repeat(10 << 20); big.value = 'x'.repeat(6 << 20); 0");
  EXPECT_FALSE(page.evaluate("inputs[1].value = 'x'.repeat(24 << 20)"));
  EXPECT_FALSE(page.evaluate("for (let nb = 0; nb < 4; ++nb) inputs.push(big.cloneNode())"));
  EXPECT_EQ(test::Eval(page, "[big.value.length, inputs[1].value]"), R"([6291456,"short"])");
}

// The options and radio buttons that unselect others once the page is full: the script fails.
TEST(WebFormMemoryTest, ControlsInsertedOnceFull) {
  WebClientConfig config;
  config.maxScriptMemory = std::size_t{8} << 20U;
  WebClient client(config);
  WebPage page = test::Navigate(client, test::PageUrl(gServer, kPage));
  test::Eval(page,
             "const byId = id => document.getElementById(id); const size = byId('size'), form = byId('form');"
             "size.innerHTML = '<option selected>a'; const option = document.createElement('option');"
             "option.selected = true; const box = document.createElement('p'); box.innerHTML = "
             "'<b></b><input type=radio name=r>'; box.lastChild.checked = true;"
             "const spare = document.createElement('p'); spare.setAttribute('spare77', '');" +
                 std::string(kFill));
  FillPage(page);
  for (const std::string_view insert : {"size.prepend(option)", "form.prepend(box)"}) {
    EXPECT_FALSE(page.evaluate(insert)) << insert;
  }
  // Room for an attribute of the size of the one removed, not for the state of the radio button it unchecks.
  test::Eval(page, "spare.removeAttribute('spare77'); 0");
  EXPECT_FALSE(page.evaluate("byId('r2').defaultChecked = true"));
  EXPECT_EQ(test::Eval(page, "byId('r2').hasAttribute('checked')"), "true");
}

}  // namespace
}  // namespace aeronet
