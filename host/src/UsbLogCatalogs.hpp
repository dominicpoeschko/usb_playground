#pragma once
// Which catalog belongs to an image: usblog's resolver for UsbLog::Printer. A catalog `<x>_string_constants.json` and
// the build's `<x>_flash.hex` are written by the same link; the hex carries the image CRC the build patched into
// Kvasir::ImageCheck's descriptor (kvasir/Util/ImageDescriptor.hpp: magic "RCIK", the CRC, the segment count, the
// segments), which is what the device's hello says. Both files are read again when they change (a rebuild while usblog
// runs).
#include "UsbLogPrinter.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <remote_fmt/catalog_helpers.hpp>
#include <remote_fmt/wire.hpp>
#include <string>
#include <uc_log/printer/HexImage.hpp>
#include <uc_log/printer/SignatureTable.hpp>
#include <vector>

namespace UsbLog {

// The CRC in an image's descriptor, from its hex; nullopt without one (not linked with IMAGE_CRC, or not patched).
// A descriptor is what the patcher writes (Descriptor in ImageDescriptor.hpp, little endian, word aligned): the magic
// 0x4B494352, the crc, a count of 1..8, the count segments, the unused slots 0 - so a lone magic word (the literal of
// a check that compares with it) is none.
inline std::optional<std::uint32_t> descriptorCrcOfHex(std::filesystem::path const& hex) {
    std::ifstream in{hex};
    if(!in) { return std::nullopt; }
    auto const segments = uc_log::printer::parseIntelHex(in);
    if(!segments) { return std::nullopt; }
    constexpr std::uint32_t      magic          = 0x4B49'4352U;
    constexpr std::size_t        maxSegments    = 8;
    constexpr std::size_t        descriptorSize = 12 + 8 * maxSegments;
    std::optional<std::uint32_t> found;
    for(auto const& seg : *segments) {
        auto const& d    = seg.data;
        auto const  word = [&d](std::size_t at) {
            return std::to_integer<std::uint32_t>(d[at])
                 | (std::to_integer<std::uint32_t>(d[at + 1]) << 8U)
                 | (std::to_integer<std::uint32_t>(d[at + 2]) << 16U)
                 | (std::to_integer<std::uint32_t>(d[at + 3]) << 24U);
        };
        for(std::size_t i = 0; i + descriptorSize <= d.size(); i += 4) {
            if(word(i) != magic) { continue; }
            std::uint32_t const count = word(i + 8);
            if(count == 0 || count > maxSegments) { continue; }
            bool unusedZero = true;
            for(std::size_t at = i + 12 + 8 * std::size_t{count}; at != i + descriptorSize; at += 4)
            {
                if(word(at) != 0) { unusedZero = false; }
            }
            if(!unusedZero) { continue; }
            std::uint32_t const crc = word(i + 4);
            if(found && *found != crc) {
                return std::nullopt;
            }   // two descriptors: not ours to guess
            found = crc;
        }
    }
    return found;
}

// The hex beside a catalog: <x>_string_constants.json -> <x>_flash.hex
inline std::filesystem::path hexOfCatalog(std::filesystem::path const& catalog) {
    std::string name = catalog.filename().string();
    auto const  pos  = name.rfind("_string_constants.json");
    if(pos == std::string::npos) { return {}; }
    return catalog.parent_path() / (name.substr(0, pos) + "_flash.hex");
}

struct Catalogs {
    std::vector<std::filesystem::path> files;   // --catalog: one; --build DIR: every catalog in DIR
    std::string                        lastError;

    std::shared_ptr<Printer::Catalog const> find(std::uint32_t imageCrc) {
        refresh();
        for(auto& [path, e] : entries) {
            if(e.crc && *e.crc == imageCrc) { return load(path, e); }
        }
        return nullptr;
    }

    // Loads a catalog without asking for its image (--no-image-check). The build writes it once, whole, after the link
    // (remote_fmt's extract_sites.py), so every key is there; remote_fmt refuses one without. "FrameCheck": true when
    // the image checks its frames (remote_fmt's marker symbol, read by extract_sites.py), false when not.
    static std::shared_ptr<Printer::Catalog const> loadFile(std::filesystem::path const& path,
                                                            std::string&                 error) {
        auto file = remote_fmt::readCatalogFile(path);   // one read, one parse
        if(!file) {
            error = path.string() + ": " + file.error();
            return nullptr;
        }
        auto c        = std::make_shared<Printer::Catalog>();
        c->name       = path.string();
        c->frameCheck = file->frameCheck == remote_fmt::FrameCheck::required;
        c->strings    = std::move(file->strings);
        if(auto table = uc_log::printer::SignatureTable::fromSites(file->sites); table) {
            c->signatures = std::move(*table);
        }
        return c;
    }

private:
    struct Entry {
        std::filesystem::file_time_type         hexTime{};
        std::filesystem::file_time_type         catalogTime{};
        std::optional<std::uint32_t>            crc;
        std::shared_ptr<Printer::Catalog const> catalog;
    };

    std::map<std::filesystem::path, Entry> entries;

    void refresh() {
        for(auto const& f : files) {
            std::error_code ec;
            auto const      hex     = hexOfCatalog(f);
            auto const      hexTime = std::filesystem::last_write_time(hex, ec);
            if(ec) { continue; }
            auto const catTime = std::filesystem::last_write_time(f, ec);
            if(ec) { continue; }
            auto& e = entries[f];
            if(e.hexTime != hexTime || e.catalogTime != catTime) {
                e = Entry{hexTime, catTime, descriptorCrcOfHex(hex), nullptr};
            }
        }
    }

    std::shared_ptr<Printer::Catalog const> load(std::filesystem::path const& path,
                                                 Entry&                       e) {
        if(!e.catalog) { e.catalog = loadFile(path, lastError); }
        return e.catalog;
    }
};
}   // namespace UsbLog
