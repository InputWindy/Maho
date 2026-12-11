/// @file
/// @brief Compile-time ordered type list and metafunctions.
#pragma once

#include <cstddef>
#include <type_traits>

namespace Maho
{

template <typename... TTypes>
struct TTypeList
{
	static constexpr std::size_t Count = sizeof...(TTypes);
};

template <typename TList, typename T>
struct TAppend;

template <typename... Ts, typename T>
struct TAppend<TTypeList<Ts...>, T>
{
	using Type = TTypeList<Ts..., T>;
};

template <typename TList, typename T>
using TAppend_t = typename TAppend<TList, T>::Type;

template <typename... TLists>
struct TConcat;

template <>
struct TConcat<>
{
	using Type = TTypeList<>;
};

template <typename... Ts>
struct TConcat<TTypeList<Ts...>>
{
	using Type = TTypeList<Ts...>;
};

template <typename... T1, typename... T2, typename... TRest>
struct TConcat<TTypeList<T1...>, TTypeList<T2...>, TRest...>
{
	using Type = typename TConcat<TTypeList<T1..., T2...>, TRest...>::Type;
};

template <typename... TLists>
using TConcat_t = typename TConcat<TLists...>::Type;

template <typename TList, typename T>
struct TContains : std::false_type {};

template <typename T, typename... TRest>
struct TContains<TTypeList<T, TRest...>, T> : std::true_type {};

template <typename THead, typename... TRest, typename T>
struct TContains<TTypeList<THead, TRest...>, T> : TContains<TTypeList<TRest...>, T> {};

template <typename TList, typename T>
inline constexpr bool TContains_v = TContains<TList, T>::value;

} // namespace Maho
