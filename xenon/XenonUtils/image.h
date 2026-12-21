#pragma once
#include <memory>
#include <string>
#include <set>
#include <section.h>
#include "symbol_table.h"

struct Image
{
    std::unique_ptr<uint8_t[]> data{};
    size_t base{};
    uint32_t size{};

    size_t entry_point{};
    std::set<Section, SectionComparer> sections{};
    SymbolTable symbols{};

    /**
     * \brief Map data to image by RVA
     * \param name Name of section
     * \param base Section RVA
     * \param size Section Size
     * \param flags Section Flags, enum SectionFlags
     * \param data Section data
     */
    void Map(const std::string_view& name, size_t base, uint32_t size, uint8_t flags, uint8_t* data);

    /**
     * \param address Virtual Address
     * \return Pointer to image owned data
     */
    const void* Find(size_t address) const;

    /**
     * \param name Name of section
     * \return Section
     */
    const Section* Find(const std::string_view& name) const;

    /**
     * \brief Load a plain (already decrypted and decompressed) Xbox 360 PE basefile.
     * The unencrypted XEX header supplies load address, entry point and import libraries.
     * \param pe Basefile bytes (a PE image, MZ header, PowerPC)
     * \param xexHeader Bytes of the XEX2 file; only the header area is read
     * \return Image, or an empty image when the inputs do not agree
     */
    static Image LoadPlainImage(const uint8_t* pe, size_t peSize, const uint8_t* xexHeader, size_t xexSize);

    /**
     * \brief Parse an ELF image (big-endian), reallocates with ownership
     */
    static Image ParseImage(const uint8_t* data, size_t size);
};

Image ElfLoadImage(const uint8_t* data, size_t size);
