#pragma once

#include <array>
#include <cstdint>
#include <platform/platform.hpp>

namespace sogen::gdi
{
    struct charset_info
    {
        uint8_t charset{};
        uint16_t code_page{};

        constexpr uint32_t packed() const
        {
            return (static_cast<uint32_t>(this->charset) << 16) | this->code_page;
        }
    };

    constexpr charset_info resolve_charset(const uint8_t charset, const uint16_t ansi_code_page, const uint16_t oem_code_page)
    {
        constexpr std::array mappings{
            charset_info{.charset = ANSI_CHARSET, .code_page = 1252},       charset_info{.charset = EASTEUROPE_CHARSET, .code_page = 1250},
            charset_info{.charset = RUSSIAN_CHARSET, .code_page = 1251},    charset_info{.charset = GREEK_CHARSET, .code_page = 1253},
            charset_info{.charset = TURKISH_CHARSET, .code_page = 1254},    charset_info{.charset = HEBREW_CHARSET, .code_page = 1255},
            charset_info{.charset = ARABIC_CHARSET, .code_page = 1256},     charset_info{.charset = BALTIC_CHARSET, .code_page = 1257},
            charset_info{.charset = VIETNAMESE_CHARSET, .code_page = 1258}, charset_info{.charset = THAI_CHARSET, .code_page = 874},
            charset_info{.charset = SHIFTJIS_CHARSET, .code_page = 932},    charset_info{.charset = HANGEUL_CHARSET, .code_page = 949},
            charset_info{.charset = JOHAB_CHARSET, .code_page = 1361},      charset_info{.charset = GB2312_CHARSET, .code_page = 936},
            charset_info{.charset = CHINESEBIG5_CHARSET, .code_page = 950}, charset_info{.charset = SYMBOL_CHARSET, .code_page = 42},
            charset_info{.charset = OEM_CHARSET, .code_page = 437},         charset_info{.charset = OEM_CHARSET, .code_page = 850},
        };
        if (charset == ANSI_CHARSET)
        {
            return {.charset = ANSI_CHARSET, .code_page = ansi_code_page};
        }
        if (charset == OEM_CHARSET)
        {
            return {.charset = OEM_CHARSET, .code_page = oem_code_page};
        }
        for (const auto& mapping : mappings)
        {
            if (charset == DEFAULT_CHARSET ? mapping.code_page == ansi_code_page : mapping.charset == charset)
            {
                return mapping;
            }
        }
        return {.charset = ANSI_CHARSET, .code_page = ansi_code_page};
    }
}
