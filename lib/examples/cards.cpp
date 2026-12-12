// cards.cpp: a stand-in for a card program, to show how C♭ scripts fit in one. Each button has a script. The program
// offers scripts a `card` module, calls `on_click` when a button is clicked, and shows what goes wrong without falling over.
#include <cstdio>
#include <map>
#include <memory>
#include <string>

#include "cflat.h"

struct Stack {                                          // as in "stack of cards"
    std::string current = "Home";
    std::map<std::string, std::string> fields{{"name", "Ada"}, {"count", "0"}};
};

// ---- what scripts can do: `import card;` ----
static const char* const CARD_MODULE = R"(
pub extern fn go_to(name: str);
pub extern fn field(name: str) -> str;
pub extern fn set_field(name: str, text: str);
pub extern fn set_number(name: str, value: i64);
)";

static std::string text(const cflat_value& v) { return std::string(static_cast<const char*>(v.data), v.len); }

static const char* go_to(void* user, const cflat_value* a, int, cflat_value*)
{
    static_cast<Stack*>(user)->current = text(a[0]);
    return nullptr;
}
static const char* field(void* user, const cflat_value* a, int, cflat_value* result)
{
    auto& fields = static_cast<Stack*>(user)->fields;
    auto it = fields.find(text(a[0]));
    if (it == fields.end()) return "this card has no such field";      // the script panics with this message
    *result = cflat_text_n(it->second.data(), it->second.size());
    return nullptr;
}
static const char* set_field(void* user, const cflat_value* a, int, cflat_value*)
{
    static_cast<Stack*>(user)->fields[text(a[0])] = text(a[1]);
    return nullptr;
}
static const char* set_number(void* user, const cflat_value* a, int, cflat_value*)
{
    static_cast<Stack*>(user)->fields[text(a[0])] = std::to_string(a[1].n.i);
    return nullptr;
}
static void message_box(void*, const char* bytes, size_t len) { std::printf("    script says: %.*s", int(len), bytes); }

// ---- a button and its script ----
class Button {
public:
    Button(const std::string& name, const std::string& script, Stack& stack) : name_(name), cf_(cflat_new(), cflat_free)
    {
        cflat* cf = cf_.get();
        cflat_set_output(cf, message_box, nullptr);
        cflat_set_limit(cf, 10000000);                  // a script that loops forever must not hang the program
        cflat_add_module(cf, "card", CARD_MODULE);
        cflat_provide(cf, "card.go_to", go_to, &stack);
        cflat_provide(cf, "card.field", field, &stack);
        cflat_provide(cf, "card.set_field", set_field, &stack);
        cflat_provide(cf, "card.set_number", set_number, &stack);
        if (cflat_load(cf, name.c_str(), script.c_str()) != CFLAT_OK) complain();
    }
    void click()
    {
        std::printf("click on %s\n", name_.c_str());
        if (cflat_has(cf_.get(), "on_click") && cflat_call(cf_.get(), "on_click", nullptr, 0, nullptr) != CFLAT_OK) complain();
    }

private:
    void complain() { std::printf("    script error: %s\n", cflat_message(cf_.get())); }
    std::string name_;
    std::unique_ptr<cflat, void (*)(cflat*)> cf_;
};

int main()
{
    Stack stack;
    Button next("next", R"(
import card;
fn on_click() { println("hello, {}", card.field("name")); card.go_to("Second"); }
)", stack);
    Button count("count", R"(
import card;
var clicks: i64 = 0;                       // kept between clicks
fn on_click() { clicks += 1; card.set_number("count", clicks * clicks); }
)", stack);
    Button broken("broken", R"(
import card;
fn on_click() { let xs = [1, 2, 3]; var i: usize = 0; loop { card.set_number("last", xs[i]); i += 1; } }
)", stack);
    Button endless("endless", "fn on_click() { loop { } }", stack);
    Button typo("typo", "fn on_click() { let x: u8 = 300; }", stack);

    next.click();
    for (int i = 0; i < 3; i++) count.click();
    broken.click();
    endless.click();
    typo.click();
    std::printf("now on card %s; fields:", stack.current.c_str());
    for (auto& f : stack.fields) std::printf(" %s=%s", f.first.c_str(), f.second.c_str());
    std::printf("\n");
}
