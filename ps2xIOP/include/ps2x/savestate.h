#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

// Save states. Every part of the machine that changes while the game runs has one serialize(Archive&)
// function, used both to save and to load, so the two can't drift apart. Parts are written as tagged
// sections, each with its length, so a load that reads a section short or long fails at that section
// instead of reading the next one as garbage.
namespace ps2x::savestate
{
    class Error : public std::runtime_error
    {
    public:
        using std::runtime_error::runtime_error;
    };

    class Archive
    {
    public:
        // Saving: the archive collects bytes into buffer().
        Archive() = default;
        // Loading: the archive reads from data, which must outlive it.
        Archive(const uint8_t *data, size_t size) : m_loading(true), m_in(data), m_inSize(size) {}

        [[nodiscard]] bool loading() const noexcept { return m_loading; }
        [[nodiscard]] bool saving() const noexcept { return !m_loading; }
        [[nodiscard]] std::vector<uint8_t> &buffer() noexcept { return m_out; }

        void bytes(void *data, size_t size)
        {
            if (size == 0u)
                return;
            if (m_loading)
            {
                if (m_inSize - m_pos < size)
                    throw Error("save state ends early in section " + m_section);
                std::memcpy(data, m_in + m_pos, size);
                m_pos += size;
            }
            else
            {
                const auto *p = static_cast<const uint8_t *>(data);
                m_out.insert(m_out.end(), p, p + size);
            }
        }

        // Any value: plain data is copied as bytes; containers, strings, optionals and variants go
        // element by element; a class with a serialize(Archive&) member serializes itself.
        template <typename T>
        void operator()(T &value) { io(value); }

        template <typename T, typename... Rest>
        void operator()(T &value, Rest &...rest)
        {
            io(value);
            (*this)(rest...);
        }

        // A value that is not plain data but is saved as bytes on purpose (for example an array of
        // structs whose only members are numbers). Pointers inside would be saved as host addresses,
        // so types with pointers must not come here.
        template <typename T>
        void raw(T &value)
        {
            static_assert(std::is_trivially_copyable_v<T>, "raw() needs a trivially copyable type");
            bytes(&value, sizeof(T));
        }

        // A named part. The body runs inside it; on load the name and length are checked.
        template <typename Body>
        void section(const char *name, Body &&body)
        {
            const std::string previous = m_section;
            m_section = name;
            std::string tag = name;
            if (m_loading)
            {
                std::string found;
                io(found);
                if (found != tag)
                    throw Error("save state has section " + found + " where " + tag + " was expected");
                uint64_t length = 0;
                io(length);
                const size_t start = m_pos;
                if (m_inSize - m_pos < length)
                    throw Error("save state section " + tag + " is cut short");
                body();
                if (m_pos - start != length)
                    throw Error("save state section " + tag + " was read with the wrong length (" +
                                std::to_string(m_pos - start) + " of " + std::to_string(length) + " bytes)");
            }
            else
            {
                io(tag);
                const size_t lengthAt = m_out.size();
                uint64_t length = 0;
                io(length);
                const size_t start = m_out.size();
                body();
                length = m_out.size() - start;
                std::memcpy(m_out.data() + lengthAt, &length, sizeof(length));
            }
            m_section = previous;
        }

        // On load, the remaining sections can be skipped by name (used to read only the header).
        [[nodiscard]] size_t position() const noexcept { return m_pos; }

    private:
        template <typename T>
        struct IsStdArray : std::false_type
        {
        };
        template <typename T, size_t N>
        struct IsStdArray<std::array<T, N>> : std::true_type
        {
        };

        template <typename T>
        static constexpr bool kHasSerialize = requires(T &t, Archive &a) { t.serialize(a); };

        template <typename T>
        void io(T &value)
        {
            if constexpr (kHasSerialize<T>)
            {
                value.serialize(*this);
            }
            else if constexpr (std::is_enum_v<T> || std::is_arithmetic_v<T>)
            {
                bytes(&value, sizeof(T));
            }
            else if constexpr (std::is_array_v<T>)
            {
                for (auto &element : value)
                    io(element);
            }
            else if constexpr (IsStdArray<T>::value)
            {
                for (auto &element : value)
                    io(element);
            }
            else if constexpr (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
            {
                bytes(&value, sizeof(T));
            }
            else
            {
                ioSpecial(value);
            }
        }

        void ioSpecial(std::string &value)
        {
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, 1u);
                value.resize(static_cast<size_t>(size));
            }
            bytes(value.data(), value.size());
        }

        template <typename T, typename A>
        void ioSpecial(std::vector<T, A> &value)
        {
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, sizeof(T) > 0 ? 1u : 0u);
                value.clear();
                value.resize(static_cast<size_t>(size));
            }
            if constexpr (std::is_arithmetic_v<T>)
                bytes(value.data(), value.size() * sizeof(T));
            else
                for (auto &element : value)
                    io(element);
        }

        void ioSpecial(std::vector<bool> &value)
        {
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, 1u);
                value.assign(static_cast<size_t>(size), false);
            }
            for (size_t i = 0; i < value.size(); ++i)
            {
                bool b = value[i];
                io(b);
                value[i] = b;
            }
        }

        template <typename T, typename A>
        void ioSpecial(std::deque<T, A> &value)
        {
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, 1u);
                value.clear();
                value.resize(static_cast<size_t>(size));
            }
            for (auto &element : value)
                io(element);
        }

        template <typename T>
        void ioSpecial(std::optional<T> &value)
        {
            bool has = value.has_value();
            io(has);
            if (m_loading)
            {
                if (has)
                    value.emplace();
                else
                    value.reset();
            }
            if (has)
                io(*value);
        }

        template <typename... Ts>
        void ioSpecial(std::variant<Ts...> &value)
        {
            uint32_t index = static_cast<uint32_t>(value.index());
            io(index);
            if (m_loading)
            {
                if (index >= sizeof...(Ts))
                    throw Error("save state has a bad variant in section " + m_section);
                emplaceIndex<0, Ts...>(value, index);
            }
            std::visit([this](auto &held) { io(held); }, value);
        }

        template <size_t I, typename... Ts>
        static void emplaceIndex(std::variant<Ts...> &value, uint32_t index)
        {
            if constexpr (I < sizeof...(Ts))
            {
                if (index == I)
                    value.template emplace<I>();
                else
                    emplaceIndex<I + 1, Ts...>(value, index);
            }
        }

        template <typename A, typename B>
        void ioSpecial(std::pair<A, B> &value)
        {
            io(value.first);
            io(value.second);
        }

        // Maps are written in key order, so the same state always gives the same bytes.
        template <typename Map>
        void ioMap(Map &value)
        {
            using Key = typename Map::key_type;
            using Mapped = typename Map::mapped_type;
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, 1u);
                value.clear();
                for (uint64_t i = 0; i < size; ++i)
                {
                    Key key{};
                    io(key);
                    Mapped mapped{};
                    io(mapped);
                    value.emplace(std::move(key), std::move(mapped));
                }
                return;
            }
            std::vector<Key> keys;
            keys.reserve(value.size());
            for (const auto &entry : value)
                keys.push_back(entry.first);
            std::sort(keys.begin(), keys.end());
            for (Key &key : keys)
            {
                io(key);
                io(value.find(key)->second);
            }
        }

        template <typename K, typename V, typename H, typename E, typename A>
        void ioSpecial(std::unordered_map<K, V, H, E, A> &value) { ioMap(value); }
        template <typename K, typename V, typename C, typename A>
        void ioSpecial(std::map<K, V, C, A> &value) { ioMap(value); }

        template <typename Set>
        void ioSet(Set &value)
        {
            using Key = typename Set::key_type;
            uint64_t size = value.size();
            io(size);
            if (m_loading)
            {
                checkCount(size, 1u);
                value.clear();
                for (uint64_t i = 0; i < size; ++i)
                {
                    Key key{};
                    io(key);
                    value.insert(std::move(key));
                }
                return;
            }
            std::vector<Key> keys(value.begin(), value.end());
            std::sort(keys.begin(), keys.end());
            for (Key &key : keys)
                io(key);
        }

        template <typename K, typename H, typename E, typename A>
        void ioSpecial(std::unordered_set<K, H, E, A> &value) { ioSet(value); }
        template <typename K, typename C, typename A>
        void ioSpecial(std::set<K, C, A> &value) { ioSet(value); }

        // A count read from a file is checked against what is left, so a damaged file can't ask for
        // gigabytes.
        void checkCount(uint64_t count, size_t minBytesEach)
        {
            if (minBytesEach != 0u && count > (m_inSize - m_pos) / minBytesEach)
                throw Error("save state has an impossible size in section " + m_section);
        }

        bool m_loading = false;
        std::vector<uint8_t> m_out;
        const uint8_t *m_in = nullptr;
        size_t m_inSize = 0;
        size_t m_pos = 0;
        std::string m_section;
    };
}
