#include <DataTypes/IDataType.h>
#include <base/Decimal.h>
#include <Common/NaNUtils.h>
#include <Common/TargetSpecific.h>
#include <Common/findExtreme.h>

namespace DB
{

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMin(const T * __restrict ptr, size_t start, size_t end)
{
    return findExtreme<T, MinComparator<T>, true, false>(ptr, nullptr, start, end);
}

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMinNotNull(const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end)
{
    return findExtremeNotNull<T, true>(ptr, condition_map, start, end);
}

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMinIf(const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end)
{
    return findExtremeIf<T, true>(ptr, condition_map, start, end);
}

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMax(const T * __restrict ptr, size_t start, size_t end)
{
    return findExtreme<T, MaxComparator<T>, true, false>(ptr, nullptr, start, end);
}

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMaxNotNull(const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end)
{
    return findExtremeNotNull<T, false>(ptr, condition_map, start, end);
}

template <typename T>
requires(has_find_extreme_implementation<T> || underlying_has_find_extreme_implementation<T>)
std::optional<T> findExtremeMaxIf(const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end)
{
    return findExtremeIf<T, false>(ptr, condition_map, start, end);
}

/// Returns the first position in [start, end) holding `value` (any NaN matches a NaN `value`), or `end`.
template <typename T>
static size_t findFirstEqual(const T * __restrict ptr, size_t start, size_t end, T value)
{
    if constexpr (is_floating_point<T>)
    {
        if (isNaN(value))
        {
            for (size_t i = start; i < end; ++i)
                if (isNaN(ptr[i]))
                    return i;
            return end;
        }
    }

    /// Compare whole blocks without an early exit so that the comparison is vectorized
    constexpr size_t block_size = std::max<size_t>(8, 64 / sizeof(T));
    size_t i = start;
    for (; i + block_size <= end; i += block_size)
    {
        bool found = false;
        for (size_t j = 0; j < block_size; ++j)
            found |= ptr[i + j] == value;
        if (found)
            break;
    }
    for (; i < end; ++i)
        if (ptr[i] == value)
            return i;
    return end;
}

/// Getting the MIN or MAX value is possible with SIMD, but getting its index isn't, so we find the value first and then
/// search for its first occurrence. The value is found chunk by chunk, remembering the first chunk that reached it, so the
/// second scan is limited to a single chunk that is still in cache.
template <typename T, bool is_min>
static std::optional<size_t> findExtremeIndex(const T * __restrict ptr, size_t start, size_t end)
{
    using U = NativeType<T>;
    const U * __restrict data = reinterpret_cast<const U *>(ptr);

    constexpr size_t chunk_size = 8192;
    std::optional<U> best;
    size_t best_chunk_begin = start;
    for (size_t chunk_begin = start; chunk_begin < end; chunk_begin += chunk_size)
    {
        size_t chunk_end = std::min(end, chunk_begin + chunk_size);
        std::optional<U> value = is_min ? findExtremeMin(data, chunk_begin, chunk_end) : findExtremeMax(data, chunk_begin, chunk_end);
        chassert(value.has_value());

        bool better = !best || (is_min ? *value < *best : *value > *best);
        /// A chunk only returns NaN if all its values are NaN
        if constexpr (is_floating_point<U>)
            better = better || (isNaN(*best) && !isNaN(*value));
        if (better)
        {
            best = value;
            best_chunk_begin = chunk_begin;
        }
    }

    if (!best)
        return std::nullopt;

    size_t best_chunk_end = std::min(end, best_chunk_begin + chunk_size);
    size_t index = findFirstEqual(data, best_chunk_begin, best_chunk_end, *best);
    chassert(index < best_chunk_end);
    return index;
}

template <typename T>
requires(has_find_extreme_index_implementation<T>)
std::optional<size_t> findExtremeMinIndex(const T * __restrict ptr, size_t start, size_t end)
{
    return findExtremeIndex<T, true>(ptr, start, end);
}

template <typename T>
requires(has_find_extreme_index_implementation<T>)
std::optional<size_t> findExtremeMaxIndex(const T * __restrict ptr, size_t start, size_t end)
{
    return findExtremeIndex<T, false>(ptr, start, end);
}

#define INSTANTIATION_VALUE(T) \
    template std::optional<T> findExtremeMin(const T * __restrict ptr, size_t start, size_t end); \
    template std::optional<T> findExtremeMinNotNull( \
        const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end); \
    template std::optional<T> findExtremeMinIf( \
        const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end); \
    template std::optional<T> findExtremeMax(const T * __restrict ptr, size_t start, size_t end); \
    template std::optional<T> findExtremeMaxNotNull( \
        const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end); \
    template std::optional<T> findExtremeMaxIf( \
        const T * __restrict ptr, const UInt8 * __restrict condition_map, size_t start, size_t end);

#define INSTANTIATION(T) \
    INSTANTIATION_VALUE(T) \
    template std::optional<size_t> findExtremeMinIndex(const T * __restrict ptr, size_t start, size_t end); \
    template std::optional<size_t> findExtremeMaxIndex(const T * __restrict ptr, size_t start, size_t end);

FOR_BASIC_NUMERIC_TYPES(INSTANTIATION)

INSTANTIATION(Decimal32)
INSTANTIATION(Decimal64)
INSTANTIATION(DateTime64)

INSTANTIATION_VALUE(Int128)
INSTANTIATION_VALUE(Int256)
INSTANTIATION_VALUE(UInt128)
INSTANTIATION_VALUE(UInt256)
INSTANTIATION_VALUE(Decimal128)
INSTANTIATION_VALUE(Decimal256)

#undef INSTANTIATION
#undef INSTANTIATION_VALUE
}
