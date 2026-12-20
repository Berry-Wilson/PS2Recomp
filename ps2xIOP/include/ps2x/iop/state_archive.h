#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ps2x::iop
{
    // Writes or reads a save state. Every part of the machine describes its state once, as a list of
    // values, and the same code saves and loads it:
    //
    //     void Timer::serialize(StateArchive &state) { state(m_count, m_mode, m_callbacks); }
    //
    // Plain structs are copied as bytes, so they must not hold pointers. Containers are handled here;
    // a type that holds any gives itself a serialize member. Loading past the end of the data or
    // into the wrong section makes ok() false and leaves the remaining values alone.
    class StateArchive
    {
    public:
        StateArchive() = default; // saving
        explicit StateArchive(std::vector<uint8_t> data) : m_data(std::move(data)), m_loading(true) {}

        [[nodiscard]] bool loading() const noexcept { return m_loading; }
        [[nodiscard]] bool ok() const noexcept { return m_ok; }
        [[nodiscard]] bool atEnd() const noexcept { return m_position == m_data.size(); }
        void fail() noexcept { m_ok = false; }
        [[nodiscard]] std::vector<uint8_t> &data() noexcept { return m_data; }

        // Marks where a part begins, so that a mismatch between saving and loading is noticed there.
        void section(const char *name)
        {
            uint32_t hash = 2166136261u;
            for (; *name; ++name)
                hash = (hash ^ static_cast<uint8_t>(*name)) * 16777619u;
            uint32_t stored = hash;
            raw(&stored, sizeof(stored));
            if (stored != hash)
                m_ok = false;
        }

        void raw(void *bytes, size_t size)
        {
            if (!m_ok || size == 0u)
                return;
            if (!m_loading)
            {
                const auto *source = static_cast<const uint8_t *>(bytes);
                m_data.insert(m_data.end(), source, source + size);
                return;
            }
            if (size > m_data.size() - m_position)
            {
                m_ok = false;
                return;
            }
            std::memcpy(bytes, m_data.data() + m_position, size);
            m_position += size;
        }

        template <typename... Ts>
        void operator()(Ts &...values)
        {
            (value(values), ...);
        }

    private:
        template <typename T>
        struct IsPair : std::false_type {};
        template <typename A, typename B>
        struct IsPair<std::pair<A, B>> : std::true_type {};

        template <typename T>
        void value(T &item)
        {
            static_assert(!std::is_pointer_v<T>, "a pointer means nothing in a save state");
            if constexpr (requires { item.serialize(*this); })
                item.serialize(*this);
            else if constexpr (IsPair<T>::value)
            {
                value(item.first);
                value(item.second);
            }
            else
            {
                static_assert(std::is_trivially_copyable_v<T>, "give this type a serialize member");
                raw(&item, sizeof(item));
            }
        }

        // The element count, bounded by the data left so that damaged data cannot ask for too much.
        size_t count(size_t current)
        {
            uint64_t stored = current;
            raw(&stored, sizeof(stored));
            if (m_loading && (!m_ok || stored > m_data.size() - m_position))
            {
                m_ok = false;
                return 0u;
            }
            return static_cast<size_t>(stored);
        }

        void value(std::string &text)
        {
            const size_t size = count(text.size());
            if (m_loading)
                text.resize(size);
            raw(text.data(), size);
        }

        template <typename T>
        void value(std::vector<T> &items)
        {
            const size_t size = count(items.size());
            if (m_loading)
                items.resize(size);
            if constexpr (std::is_trivially_copyable_v<T> && !requires(T &item) { item.serialize(*this); })
                raw(items.data(), size * sizeof(T));
            else
                for (T &item : items)
                    value(item);
        }

        template <typename T>
        void value(std::deque<T> &items)
        {
            const size_t size = count(items.size());
            if (m_loading)
                items.resize(size);
            for (T &item : items)
                value(item);
        }

        template <typename T, size_t N>
        void value(std::array<T, N> &items)
        {
            if constexpr (std::is_trivially_copyable_v<T>)
                raw(items.data(), sizeof(T) * N);
            else
                for (T &item : items)
                    value(item);
        }

        template <typename T>
        void value(std::optional<T> &item)
        {
            bool present = item.has_value();
            value(present);
            if (m_loading)
                present ? (void)item.emplace() : item.reset();
            if (present)
                value(*item);
        }

        template <typename Map>
        void mapValue(Map &items)
        {
            const size_t size = count(items.size());
            if (!m_loading)
            {
                for (auto &[key, item] : items)
                {
                    auto copy = key;
                    value(copy);
                    value(item);
                }
                return;
            }
            items.clear();
            for (size_t i = 0; i < size && m_ok; ++i)
            {
                typename Map::key_type key{};
                typename Map::mapped_type item{};
                value(key);
                value(item);
                items.emplace(std::move(key), std::move(item));
            }
        }

        template <typename K, typename V>
        void value(std::map<K, V> &items) { mapValue(items); }
        template <typename K, typename V>
        void value(std::multimap<K, V> &items) { mapValue(items); }
        template <typename K, typename V>
        void value(std::unordered_map<K, V> &items) { mapValue(items); }

        template <typename T>
        void value(std::unordered_set<T> &items)
        {
            const size_t size = count(items.size());
            if (!m_loading)
            {
                for (T item : items)
                    value(item);
                return;
            }
            items.clear();
            for (size_t i = 0; i < size && m_ok; ++i)
            {
                T item{};
                value(item);
                items.insert(std::move(item));
            }
        }

        std::vector<uint8_t> m_data;
        size_t m_position = 0u;
        bool m_loading = false;
        bool m_ok = true;
    };
}
