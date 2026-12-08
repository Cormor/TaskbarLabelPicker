#pragma once
#include <winrt/Windows.Foundation.h>

namespace winrt::Microsoft::UI::Xaml::Controls {

struct IItemsRepeater;
struct ItemsRepeater;

}  // namespace winrt::Microsoft::UI::Xaml::Controls

namespace winrt::impl {

template <>
struct category<winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater> {
    using type = interface_category;
};
template <>
struct category<winrt::Microsoft::UI::Xaml::Controls::ItemsRepeater> {
    using type = class_category;
};
template <>
inline constexpr guid guid_v<winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater>{
    0x0BD894F2, 0xEDFC, 0x5DDF, {0xA1, 0x66, 0x2D, 0xB1, 0x4B, 0xBF, 0xDF, 0x35}};
template <>
struct default_interface<winrt::Microsoft::UI::Xaml::Controls::ItemsRepeater> {
    using type = winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater;
};

template <>
struct abi<winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater> {
    struct __declspec(novtable) type : inspectable_abi {
        virtual int32_t __stdcall get_ItemsSource(void** value) noexcept = 0;
    };
};

template <typename D>
struct consume_Microsoft_UI_Xaml_Controls_IItemsRepeater {
    [[nodiscard]] auto ItemsSource() const {
        void* value{};
        check_hresult(WINRT_IMPL_SHIM(winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater)->get_ItemsSource(&value));
        return winrt::Windows::Foundation::IInspectable{value, take_ownership_from_abi};
    }
};

template <>
struct consume<winrt::Microsoft::UI::Xaml::Controls::IItemsRepeater> {
    template <typename D>
    using type = consume_Microsoft_UI_Xaml_Controls_IItemsRepeater<D>;
};

}  // namespace winrt::impl

namespace winrt::Microsoft::UI::Xaml::Controls {

struct __declspec(empty_bases) IItemsRepeater
    : winrt::Windows::Foundation::IInspectable,
      impl::consume_t<IItemsRepeater> {
    IItemsRepeater(std::nullptr_t = nullptr) noexcept {}
    IItemsRepeater(void* ptr, take_ownership_from_abi_t) noexcept
        : winrt::Windows::Foundation::IInspectable(ptr, take_ownership_from_abi) {}
};

struct __declspec(empty_bases) ItemsRepeater : IItemsRepeater {
    ItemsRepeater(std::nullptr_t = nullptr) noexcept {}
    ItemsRepeater(void* ptr, take_ownership_from_abi_t) noexcept
        : IItemsRepeater(ptr, take_ownership_from_abi) {}
};

}  // namespace winrt::Microsoft::UI::Xaml::Controls
