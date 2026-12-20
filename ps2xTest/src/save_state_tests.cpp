#include "MiniTest.h"
#include "ps2x/iop/state_archive.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <deque>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using ps2x::iop::StateArchive;

namespace
{
    struct Plain
    {
        uint32_t a = 0;
        float b = 0.0f;
    };

    struct Machine
    {
        uint32_t counter = 0;
        std::string name;
        std::vector<Plain> plain;
        std::deque<std::string> texts;
        std::map<int, std::vector<uint32_t>> lists;
        std::unordered_map<std::string, uint32_t> byName;
        std::unordered_set<uint32_t> set;
        std::optional<std::string> maybe;

        void serialize(StateArchive &state)
        {
            state.section("machine");
            state(counter, name, plain, texts, lists, byName, set, maybe);
        }
    };
}

void register_save_state_tests()
{
    MiniTest::Case("SaveState", [](TestCase &tc)
    {
        tc.Run("values and containers come back as they were", [](TestCase &t)
        {
            Machine saved;
            saved.counter = 7u;
            saved.name = "kite";
            saved.plain = {{1u, 0.5f}, {2u, 1.5f}};
            saved.texts = {"one", "", "three"};
            saved.lists = {{-3, {1u, 2u}}, {9, {}}};
            saved.byName = {{"a", 1u}, {"b", 2u}};
            saved.set = {5u, 6u};
            saved.maybe = "here";
            StateArchive out;
            saved.serialize(out);

            Machine loaded;
            loaded.texts = {"old"};
            loaded.set = {1u};
            StateArchive in(out.data());
            loaded.serialize(in);
            t.IsTrue(in.ok() && in.atEnd(), "the whole state is read");
            t.Equals(loaded.counter, 7u, "a number");
            t.Equals(loaded.name, std::string("kite"), "a string");
            t.IsTrue(loaded.plain.size() == 2u && loaded.plain[1].a == 2u && loaded.plain[1].b == 1.5f, "plain structs");
            t.IsTrue(loaded.texts == saved.texts && loaded.lists == saved.lists && loaded.byName == saved.byName &&
                         loaded.set == saved.set && loaded.maybe == saved.maybe,
                     "containers, with what was there before gone");
        });

        tc.Run("a state that is cut short or is for something else is noticed", [](TestCase &t)
        {
            Machine machine;
            machine.name = "a name that is long enough";
            StateArchive out;
            machine.serialize(out);
            std::vector<uint8_t> cut = out.data();
            cut.resize(cut.size() / 2u);
            Machine loaded;
            StateArchive in(cut);
            loaded.serialize(in);
            t.IsFalse(in.ok(), "cut short");
            StateArchive other(out.data());
            other.section("something else");
            t.IsFalse(other.ok(), "another section");
        });

        tc.Run("the IOP saves to the same bytes after loading", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem first(host);
            StateArchive out;
            first.serialize(out);
            t.IsTrue(out.ok(), "it saves");
            ps2x::iop::IopSubsystem second(host);
            StateArchive in(out.data());
            second.serialize(in);
            t.IsTrue(in.ok() && in.atEnd(), "it loads completely");
            StateArchive again;
            second.serialize(again);
            t.IsTrue(again.data() == out.data(), "and is the same machine");
        });
    });
}
