#include "native/manual_map.hpp"

#include "native/iat_hook.hpp"
#include "native/pe_export.hpp"
#include "native/proc_mem.hpp"
#include "utils/utils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace proton_inject {

namespace {

constexpr std::size_t kStubBudget = 192;
// result, state, function, four arguments, original target, old protection
constexpr std::size_t kDataSize = 80;
constexpr std::size_t kDataResult = 0;
constexpr std::size_t kDataState = 8;
constexpr std::size_t kDataFunction = 16;
constexpr std::size_t kDataArgs = 24;
constexpr std::size_t kDataOriginal = 56;
constexpr std::size_t kDataOldProtect = 64;
constexpr std::size_t kScratchSize = 4096;
constexpr std::size_t kMaxSections = 96;
constexpr std::size_t kMaxDescriptors = 1024;
constexpr std::size_t kMaxThunks = 65536;
constexpr std::size_t kMaxCallbacks = 64;
constexpr std::size_t kMaxName = 512;
constexpr std::size_t kMaxDllBytes = 64 * 1024 * 1024;
constexpr auto kCallTimeout = std::chrono::seconds(5);
constexpr auto kMapTimeout = std::chrono::seconds(30);

constexpr std::uint64_t kMemCommitReserve = 0x3000;
constexpr std::uint64_t kMemRelease = 0x8000;
constexpr std::uint64_t kPageReadonly = 0x02;
constexpr std::uint64_t kPageReadWrite = 0x04;
constexpr std::uint64_t kPageExecuteRead = 0x20;
constexpr std::uint64_t kPageExecuteReadWrite = 0x40;

constexpr std::uint32_t kScnMemExecute = 0x2000'0000;
constexpr std::uint32_t kScnMemWrite = 0x8000'0000;

std::expected<std::uint16_t, std::string> u16_at(std::span<const std::uint8_t> bytes,
                                                 const std::size_t at) {
    if (at > bytes.size() || bytes.size() - at < 2) {
        return std::unexpected("Read outside the image");
    }
    return static_cast<std::uint16_t>(bytes[at] | (bytes[at + 1] << 8));
}

std::expected<std::uint32_t, std::string> u32_at(std::span<const std::uint8_t> bytes,
                                                 const std::size_t at) {
    if (at > bytes.size() || bytes.size() - at < 4) {
        return std::unexpected("Read outside the image");
    }
    return static_cast<std::uint32_t>(bytes[at]) |
           (static_cast<std::uint32_t>(bytes[at + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[at + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[at + 3]) << 24);
}

std::expected<std::uint64_t, std::string> u64_at(std::span<const std::uint8_t> bytes,
                                                 const std::size_t at) {
    if (at > bytes.size() || bytes.size() - at < 8) {
        return std::unexpected("Read outside the image");
    }
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[at + static_cast<std::size_t>(i)]) << (8 * i);
    }
    return value;
}

std::expected<void, std::string> put_u32(std::span<std::uint8_t> image, const std::size_t at,
                                         const std::uint32_t value) {
    if (at > image.size() || image.size() - at < 4) {
        return std::unexpected("Write outside the image");
    }
    for (int i = 0; i < 4; ++i) {
        image[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(value >> (8 * i));
    }
    return {};
}

std::expected<void, std::string> put_u64(std::span<std::uint8_t> image, const std::size_t at,
                                         const std::uint64_t value) {
    if (at > image.size() || image.size() - at < 8) {
        return std::unexpected("Write outside the image");
    }
    for (int i = 0; i < 8; ++i) {
        image[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(value >> (8 * i));
    }
    return {};
}

std::expected<std::string, std::string> cstr(std::span<const std::uint8_t> image,
                                             const std::size_t at) {
    if (at >= image.size()) {
        return std::unexpected("String outside the image");
    }
    const auto rest = image.subspan(at);
    const auto limit = std::min(rest.size(), kMaxName);
    for (std::size_t i = 0; i < limit; ++i) {
        if (rest[i] == 0) {
            return std::string(reinterpret_cast<const char*>(rest.data()), i);
        }
    }
    return std::unexpected("Unterminated import string");
}

std::expected<void, std::string> write_string(const ProcMem& mem, const std::uintptr_t scratch,
                                              const std::string_view value) {
    if (value.size() + 1 > kScratchSize) {
        return std::unexpected("Import string exceeds the scratch buffer");
    }
    std::vector<std::byte> bytes(value.size() + 1, std::byte{0});
    if (!value.empty()) {
        std::memcpy(bytes.data(), value.data(), value.size());
    }
    return mem.write(scratch, bytes);
}

void emit(std::vector<std::uint8_t>& out, std::initializer_list<std::uint8_t> bytes) {
    out.insert(out.end(), bytes);
}

void emit64(std::vector<std::uint8_t>& out, std::initializer_list<std::uint8_t> opcode,
            const std::uint64_t value) {
    out.insert(out.end(), opcode);
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
}

// Build the command stub. It claims the block with 1 -> 2, runs the
// command, publishes the result with state 3, restores every register and
// tail-calls the original import with the caller's arguments intact.
std::vector<std::uint8_t> build_stub(const std::uintptr_t data) {
    std::vector<std::uint8_t> out;
    out.reserve(kStubBudget);
    emit(out, {0xf3, 0x0f, 0x1e, 0xfa});                    // endbr64
    emit(out, {0x9c});                                      // pushfq
    emit(out, {0x50, 0x51, 0x52, 0x53, 0x55, 0x56, 0x57});  // push rax rcx rdx rbx rbp rsi rdi
    emit(out, {0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});  // push r8 r9 r10 r11
    emit64(out, {0x48, 0xbb}, data);                              // mov rbx, data
    emit(out, {0xb8, 1, 0, 0, 0});                                // mov eax, 1
    emit(out, {0xba, 2, 0, 0, 0});                                // mov edx, 2
    emit(out, {0xf0, 0x48, 0x0f, 0xb1, 0x53, 0x08});              // lock cmpxchg [rbx+8], rdx
    const std::size_t jne = out.size();
    emit(out, {0x75, 0});                             // jne skip
    emit(out, {0x48, 0x8b, 0x43, 0x10});              // mov rax, [rbx+16]
    emit(out, {0x48, 0x8b, 0x4b, 0x18});              // mov rcx, [rbx+24]
    emit(out, {0x48, 0x8b, 0x53, 0x20});              // mov rdx, [rbx+32]
    emit(out, {0x4c, 0x8b, 0x43, 0x28});              // mov r8, [rbx+40]
    emit(out, {0x4c, 0x8b, 0x4b, 0x30});              // mov r9, [rbx+48]
    emit(out, {0x48, 0x83, 0xec, 0x28});              // sub rsp, 0x28
    emit(out, {0xff, 0xd0});                          // call rax
    emit(out, {0x48, 0x83, 0xc4, 0x28});              // add rsp, 0x28
    emit(out, {0x48, 0x89, 0x03});                    // mov [rbx], rax
    emit(out, {0x48, 0xc7, 0x43, 0x08, 3, 0, 0, 0});  // mov qword [rbx+8], 3
    const std::size_t skip = out.size();
    out[jne + 1] = static_cast<std::uint8_t>(skip - jne - 2);
    emit(out, {0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58, 0x5f, 0x5e, 0x5d, 0x5b, 0x5a, 0x59,
               0x58, 0x9d});
    emit64(out, {0x49, 0xbb}, data);      // mov r11, data
    emit(out, {0x49, 0x8b, 0x43, 0x38});  // mov rax, [r11+56]
    emit(out, {0xff, 0xe0});              // jmp rax
    return out;
}

struct Caller {
    const ProcMem* mem = nullptr;
    std::uintptr_t data = 0;
    std::chrono::steady_clock::time_point deadline{};

    std::expected<std::uint64_t, std::string> call(const std::uintptr_t function,
                                                   const std::array<std::uint64_t, 4>& args) const {
        if (auto err = mem->write_value<std::uint64_t>(data + kDataResult, 0); !err) {
            return std::unexpected(err.error());
        }
        if (auto err = mem->write_value<std::uint64_t>(data + kDataFunction, function); !err) {
            return std::unexpected(err.error());
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (auto err = mem->write_value<std::uint64_t>(data + kDataArgs + i * 8, args[i]);
                !err) {
                return std::unexpected(err.error());
            }
        }
        if (auto err = mem->write_value<std::uint64_t>(data + kDataState, 1); !err) {
            return std::unexpected(err.error());
        }
        const auto call_deadline =
            std::min(std::chrono::steady_clock::now() + kCallTimeout, deadline);
        while (true) {
            const auto state = mem->read_value<std::uint64_t>(data + kDataState);
            if (!state) {
                return std::unexpected(state.error());
            }
            if (*state == 3) {
                break;
            }
            if (*state != 1 && *state != 2) {
                return std::unexpected("Loader stub reached unexpected state " +
                                       std::to_string(*state));
            }
            if (std::chrono::steady_clock::now() >= call_deadline) {
                return std::unexpected(
                    "Timed out waiting for the game to call the hooked import. Restart before "
                    "retrying.");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto result = mem->read_value<std::uint64_t>(data + kDataResult);
        if (!result) {
            return std::unexpected(result.error());
        }
        if (auto err = mem->write_value<std::uint64_t>(data + kDataState, 0); !err) {
            return std::unexpected(err.error());
        }
        return *result;
    }
};

// Restore the import slot on every return path after the hook is installed.
// The stub bytes stay in the cave because a caller may already hold the
// pointer.
struct Restore {
    const ProcMem* mem = nullptr;
    std::uintptr_t slot = 0;
    std::uintptr_t original = 0;
    std::uintptr_t stub = 0;
    bool active = true;

    Restore(const ProcMem& mem_ref, const std::uintptr_t slot_addr,
            const std::uintptr_t original_addr, const std::uintptr_t stub_addr)
        : mem(&mem_ref), slot(slot_addr), original(original_addr), stub(stub_addr) {}

    Restore(const Restore&) = delete;
    Restore& operator=(const Restore&) = delete;

    ~Restore() { restore_now(); }

    void restore_now() {
        if (!active) {
            return;
        }
        active = false;
        const auto current = mem->read_value<std::uint64_t>(slot);
        if (current && *current == stub) {
            if (auto err = mem->write_value<std::uint64_t>(slot, original); !err) {
                debug("IAT restoration failed: " + err.error());
            }
        }
    }
};

struct Section {
    std::uint32_t rva = 0;
    std::uint32_t vsize = 0;
    std::uint32_t raw = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t flags = 0;
};

struct Tls {
    std::vector<std::uint8_t> template_data;
    std::uint32_t index_rva = 0;
    std::vector<std::uint64_t> callbacks;
    std::uint32_t zero = 0;
};

struct FileImage {
    std::span<const std::uint8_t> bytes;
    std::uint64_t image_base = 0;
    std::uint32_t size = 0;
    std::uint32_t headers = 0;
    std::uint32_t entry = 0;
    std::vector<Section> sections;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> reloc;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> imports;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> tls_dir;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> exception;

    static std::expected<FileImage, std::string> parse(std::span<const std::uint8_t> bytes) {
        if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z') {
            return std::unexpected("DLL has no DOS header");
        }
        const auto pe_opt = u32_at(bytes, 0x3c);
        if (!pe_opt) {
            return std::unexpected(pe_opt.error());
        }
        const std::size_t pe = *pe_opt;
        if (pe > bytes.size() || bytes.size() - pe < 24) {
            return std::unexpected("DLL has an invalid PE header");
        }
        if (bytes[pe] != 'P' || bytes[pe + 1] != 'E' || bytes[pe + 2] != 0 || bytes[pe + 3] != 0) {
            return std::unexpected("DLL has an invalid PE header");
        }
        const auto machine = u16_at(bytes, pe + 4);
        if (!machine || *machine != 0x8664) {
            return std::unexpected("Expected an AMD64 PE image");
        }
        const auto count_opt = u16_at(bytes, pe + 6);
        const auto optional_size_opt = u16_at(bytes, pe + 20);
        if (!count_opt || !optional_size_opt) {
            return std::unexpected("Invalid PE32+ headers");
        }
        const std::size_t count = *count_opt;
        const std::size_t optional_size = *optional_size_opt;
        const std::size_t optional = pe + 24;
        if (count < 1 || count > kMaxSections || optional_size < 128 || optional_size > 4096 ||
            optional + optional_size > bytes.size()) {
            return std::unexpected("Invalid PE32+ headers");
        }
        const auto magic = u16_at(bytes, optional);
        if (!magic || *magic != 0x20b) {
            return std::unexpected("Invalid PE32+ headers");
        }
        const auto characteristics = u16_at(bytes, pe + 22);
        if (!characteristics || (*characteristics & 0x2000) == 0) {
            return std::unexpected("Expected a DLL image");
        }
        const auto image_base = u64_at(bytes, optional + 24);
        const auto entry = u32_at(bytes, optional + 16);
        const auto size = u32_at(bytes, optional + 56);
        const auto headers = u32_at(bytes, optional + 60);
        if (!image_base || !entry || !size || !headers) {
            return std::unexpected("Invalid image size or entry point");
        }
        if (*size < 4096 || *size > 0x8000'0000 || *headers == 0 || *headers > *size ||
            *headers > bytes.size() || *entry >= *size) {
            return std::unexpected("Invalid image size or entry point");
        }
        const auto directories = u32_at(bytes, optional + 108);
        if (!directories) {
            return std::unexpected("Invalid PE32+ headers");
        }
        const auto directory = [&](const std::uint32_t index)
            -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
            if (index >= *directories ||
                112 + (static_cast<std::size_t>(index) + 1) * 8 > optional_size) {
                return std::nullopt;
            }
            const std::size_t at = optional + 112 + static_cast<std::size_t>(index) * 8;
            const auto rva = u32_at(bytes, at);
            const auto length = u32_at(bytes, at + 4);
            if (!rva || !length || *rva == 0 || *length == 0 ||
                static_cast<std::uint64_t>(*rva) + *length > *size) {
                return std::nullopt;
            }
            return std::pair{*rva, *length};
        };
        const std::size_t table = optional + optional_size;
        std::vector<Section> sections;
        sections.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t at = table + index * 40;
            if (at > bytes.size() || bytes.size() - at < 40) {
                return std::unexpected("Section table outside the file");
            }
            const auto vsize = u32_at(bytes, at + 8);
            const auto rva = u32_at(bytes, at + 12);
            const auto raw_size = u32_at(bytes, at + 16);
            const auto raw = u32_at(bytes, at + 20);
            const auto flags = u32_at(bytes, at + 36);
            if (!vsize || !rva || !raw_size || !raw || !flags) {
                return std::unexpected("Section table outside the file");
            }
            if (static_cast<std::uint64_t>(*rva) + *vsize > *size ||
                static_cast<std::uint64_t>(*raw) + *raw_size > bytes.size()) {
                return std::unexpected("Section lies outside the image or file");
            }
            sections.push_back(Section{*rva, *vsize, *raw, *raw_size, *flags});
        }
        FileImage image;
        image.bytes = bytes;
        image.image_base = *image_base;
        image.size = *size;
        image.headers = *headers;
        image.entry = *entry;
        image.sections = std::move(sections);
        image.reloc = directory(5);
        image.imports = directory(1);
        image.tls_dir = directory(9);
        image.exception = directory(3);
        return image;
    }

    std::expected<std::vector<std::uint8_t>, std::string> build() const {
        std::vector<std::uint8_t> image(size, 0);
        std::copy_n(bytes.begin(), headers, image.begin());
        for (const auto& section : sections) {
            const std::size_t length = std::min(section.raw_size, section.vsize);
            if (length == 0) {
                continue;
            }
            if (section.raw > bytes.size() || bytes.size() - section.raw < length ||
                section.rva > image.size() || image.size() - section.rva < length) {
                return std::unexpected("Section data outside the file");
            }
            std::copy_n(bytes.begin() + section.raw, length, image.begin() + section.rva);
        }
        return image;
    }

    std::expected<void, std::string> relocate(std::vector<std::uint8_t>& image,
                                              const std::uint64_t delta) const {
        if (!reloc) {
            return {};
        }
        const auto [rva, length] = *reloc;
        const std::size_t end = static_cast<std::size_t>(rva) + length;
        if (end > image.size()) {
            return std::unexpected("Relocation directory outside the image");
        }
        std::size_t at = rva;
        while (at + 8 <= end) {
            const auto page = u32_at(image, at);
            const auto block = u32_at(image, at + 4);
            if (!page || !block || *block < 8 || at + *block > end) {
                return std::unexpected("Invalid relocation block");
            }
            for (std::size_t index = 0; index < (*block - 8) / 2; ++index) {
                const auto entry = u16_at(image, at + 8 + index * 2);
                if (!entry) {
                    return std::unexpected(entry.error());
                }
                const std::uint16_t kind = static_cast<std::uint16_t>(*entry >> 12);
                const std::size_t target = *page + (*entry & 0x0fff);
                if (kind == 0) {
                    continue;
                }
                if (kind == 3) {
                    const auto value = u32_at(image, target);
                    if (!value) {
                        return std::unexpected(value.error());
                    }
                    if (auto err =
                            put_u32(image, target, *value + static_cast<std::uint32_t>(delta));
                        !err) {
                        return err;
                    }
                } else if (kind == 10) {
                    const auto value = u64_at(image, target);
                    if (!value) {
                        return std::unexpected(value.error());
                    }
                    if (auto err = put_u64(image, target, *value + delta); !err) {
                        return err;
                    }
                } else {
                    return std::unexpected("Unsupported relocation type " + std::to_string(kind));
                }
            }
            at += *block;
        }
        return {};
    }

    std::expected<void, std::string> resolve_imports(std::vector<std::uint8_t>& image,
                                                     const ProcMem& mem, const Caller& caller,
                                                     const std::uintptr_t scratch,
                                                     const std::uintptr_t load_library,
                                                     const std::uintptr_t get_proc) const {
        if (!imports) {
            return {};
        }
        const auto [rva, length] = *imports;
        const std::size_t end = static_cast<std::size_t>(rva) + length;
        if (end > image.size()) {
            return std::unexpected("Import directory outside the image");
        }
        std::unordered_map<std::string, std::uint64_t> handles;
        std::size_t at = rva;
        std::size_t descriptors = 0;
        while (at + 20 <= end) {
            const auto original = u32_at(image, at);
            const auto name = u32_at(image, at + 12);
            const auto first = u32_at(image, at + 16);
            if (!original || !name || !first) {
                return std::unexpected("Invalid import descriptor");
            }
            if (*original == 0 && *name == 0 && *first == 0) {
                break;
            }
            ++descriptors;
            if (descriptors > kMaxDescriptors) {
                return std::unexpected("Too many import descriptors");
            }
            const auto dll_opt = cstr(image, *name);
            if (!dll_opt) {
                return std::unexpected(dll_opt.error());
            }
            const std::string& dll = *dll_opt;
            std::uint64_t handle = 0;
            if (const auto it = handles.find(dll); it != handles.end()) {
                handle = it->second;
            } else {
                if (auto err = write_string(mem, scratch, dll); !err) {
                    return err;
                }
                const auto loaded = caller.call(load_library, {scratch, 0, 0, 0});
                if (!loaded) {
                    return std::unexpected(loaded.error());
                }
                if (*loaded == 0) {
                    return std::unexpected("LoadLibraryA failed for " + dll);
                }
                handle = *loaded;
                handles.emplace(dll, handle);
            }
            const std::uint32_t lookup = *original != 0 ? *original : *first;
            std::size_t index = 0;
            while (true) {
                if (index >= kMaxThunks) {
                    return std::unexpected("Import thunk table is too long");
                }
                const auto thunk = u64_at(image, static_cast<std::size_t>(lookup) + index * 8);
                if (!thunk) {
                    return std::unexpected(thunk.error());
                }
                if (*thunk == 0) {
                    break;
                }
                std::uint64_t address = 0;
                if ((*thunk >> 63) != 0) {
                    const auto resolved = caller.call(get_proc, {handle, *thunk & 0xffff, 0, 0});
                    if (!resolved) {
                        return std::unexpected(resolved.error());
                    }
                    address = *resolved;
                } else {
                    const auto import_name = cstr(image, static_cast<std::size_t>(*thunk) + 2);
                    if (!import_name) {
                        return std::unexpected(import_name.error());
                    }
                    if (auto err = write_string(mem, scratch, *import_name); !err) {
                        return err;
                    }
                    const auto resolved = caller.call(get_proc, {handle, scratch, 0, 0});
                    if (!resolved) {
                        return std::unexpected(resolved.error());
                    }
                    address = *resolved;
                }
                if (address == 0) {
                    return std::unexpected("GetProcAddress failed in " + dll);
                }
                if (auto err =
                        put_u64(image, static_cast<std::size_t>(*first) + index * 8, address);
                    !err) {
                    return err;
                }
                ++index;
            }
            at += 20;
        }
        return {};
    }

    std::expected<std::optional<Tls>, std::string> tls(const std::vector<std::uint8_t>& image,
                                                       const std::uint64_t base) const {
        if (!tls_dir) {
            return std::optional<Tls>{};
        }
        const std::size_t at = tls_dir->first;
        if (at + 40 > image.size()) {
            return std::unexpected("TLS directory outside the image");
        }
        const auto start_abs = u64_at(image, at);
        const auto end_abs = u64_at(image, at + 8);
        const auto index_abs = u64_at(image, at + 16);
        const auto callbacks = u64_at(image, at + 24);
        const auto zero = u32_at(image, at + 32);
        if (!start_abs || !end_abs || !index_abs || !callbacks || !zero) {
            return std::unexpected("TLS directory outside the image");
        }
        const std::uint64_t start = *start_abs - base;
        const std::uint64_t finish = *end_abs - base;
        const std::uint64_t index = *index_abs - base;
        if (finish < start || finish > size || index > size || size - index < 4) {
            return std::unexpected("TLS directory points outside the image");
        }
        Tls result;
        result.template_data.assign(image.begin() + static_cast<std::ptrdiff_t>(start),
                                    image.begin() + static_cast<std::ptrdiff_t>(finish));
        result.index_rva = static_cast<std::uint32_t>(index);
        result.zero = *zero;
        if (*callbacks != 0) {
            std::uint64_t cursor = *callbacks - base;
            while (cursor + 8 <= size && result.callbacks.size() < kMaxCallbacks) {
                const auto value = u64_at(image, static_cast<std::size_t>(cursor));
                if (!value) {
                    return std::unexpected(value.error());
                }
                if (*value == 0) {
                    break;
                }
                result.callbacks.push_back(*value);
                cursor += 8;
            }
        }
        return result;
    }

    std::expected<void, std::string> protect(const Caller& caller, const std::uint64_t base,
                                             const std::uint64_t virtual_protect) const {
        const std::uint64_t old = caller.data + kDataOldProtect;
        const auto headers_result =
            caller.call(virtual_protect, {base, headers, kPageReadonly, old});
        if (!headers_result) {
            return std::unexpected(headers_result.error());
        }
        if (*headers_result == 0) {
            return std::unexpected("VirtualProtect failed for the headers");
        }
        for (const auto& section : sections) {
            if (section.vsize == 0) {
                continue;
            }
            const std::uint64_t protection = (section.flags & kScnMemExecute) != 0
                                                 ? kPageExecuteRead
                                             : (section.flags & kScnMemWrite) != 0 ? kPageReadWrite
                                                                                   : kPageReadonly;
            const auto protected_result =
                caller.call(virtual_protect, {base + section.rva, section.vsize, protection, old});
            if (!protected_result) {
                return std::unexpected(protected_result.error());
            }
            if (*protected_result == 0) {
                return std::unexpected("VirtualProtect failed for section at " +
                                       hex_addr(section.rva));
            }
        }
        return {};
    }
};

struct RemoteImage {
    const ProcMem* mem = nullptr;
    std::uintptr_t base = 0;
    std::uint32_t size = 0;
    std::uintptr_t optional = 0;
    std::uint16_t optional_size = 0;
    std::uint16_t sections = 0;

    static std::expected<RemoteImage, std::string> open(const ProcMem& mem_ref,
                                                        const std::uintptr_t base_addr) {
        const auto dos = mem_ref.read_value<std::uint16_t>(base_addr);
        if (!dos || *dos != 0x5a4d) {
            return std::unexpected("Invalid DOS image");
        }
        const auto pe_opt = mem_ref.read_value<std::uint32_t>(base_addr + 0x3c);
        if (!pe_opt || *pe_opt < 64 || *pe_opt > 4096) {
            return std::unexpected("Invalid PE header offset");
        }
        const std::uintptr_t nt = base_addr + *pe_opt;
        const auto signature = mem_ref.read_value<std::uint32_t>(nt);
        const auto machine = mem_ref.read_value<std::uint16_t>(nt + 4);
        if (!signature || *signature != 0x0000'4550 || !machine || *machine != 0x8664) {
            return std::unexpected("Expected an AMD64 PE image");
        }
        const auto section_count = mem_ref.read_value<std::uint16_t>(nt + 6);
        const auto optional_size = mem_ref.read_value<std::uint16_t>(nt + 20);
        const std::uintptr_t optional = nt + 24;
        const auto magic = mem_ref.read_value<std::uint16_t>(optional);
        if (!section_count || !optional_size || !magic || *section_count < 1 ||
            *section_count > kMaxSections || *optional_size < 128 || *optional_size > 4096 ||
            *magic != 0x20b) {
            return std::unexpected("Invalid PE32+ headers");
        }
        const auto image_size = mem_ref.read_value<std::uint32_t>(optional + 56);
        if (!image_size || *image_size < 4096 || *image_size > 0x8000'0000 ||
            base_addr > static_cast<std::uintptr_t>(-1) - *image_size) {
            return std::unexpected("Invalid image size");
        }
        RemoteImage image;
        image.mem = &mem_ref;
        image.base = base_addr;
        image.size = *image_size;
        image.optional = optional;
        image.optional_size = *optional_size;
        image.sections = *section_count;
        return image;
    }

    struct Cave {
        std::uintptr_t start = 0;
        std::uintptr_t end = 0;
        bool exec = false;
        bool write = false;
    };

    std::expected<std::vector<Cave>, std::string> caves() const {
        const auto align_opt = mem->read_value<std::uint32_t>(optional + 32);
        if (!align_opt || *align_opt == 0 || (*align_opt & (*align_opt - 1)) != 0 ||
            *align_opt > 65536) {
            return std::unexpected("Invalid PE section alignment");
        }
        const std::uint64_t align = *align_opt;
        const std::uintptr_t table = optional + optional_size;

        struct RawSection {
            std::uint64_t rva;
            std::uint64_t size;
            std::uint32_t flags;
        };

        std::vector<RawSection> raw_sections;
        raw_sections.reserve(sections);
        for (std::size_t i = 0; i < sections; ++i) {
            const std::uintptr_t at = table + i * 40;
            if (at + 40 > base + size) {
                return std::unexpected("Invalid section table");
            }
            const auto rva = mem->read_value<std::uint32_t>(at + 12);
            const auto section_size = mem->read_value<std::uint32_t>(at + 8);
            const auto flags = mem->read_value<std::uint32_t>(at + 36);
            if (!rva || !section_size || !flags) {
                return std::unexpected("Invalid section table");
            }
            raw_sections.push_back(RawSection{*rva, *section_size, *flags});
        }
        std::sort(
            raw_sections.begin(), raw_sections.end(),
            [](const RawSection& left, const RawSection& right) { return left.rva < right.rva; });
        std::vector<Cave> caves;
        for (std::size_t i = 0; i < raw_sections.size(); ++i) {
            const auto& section = raw_sections[i];
            if (section.size == 0) {
                continue;
            }
            const std::uint64_t start = section.rva + section.size;
            const std::uint64_t aligned = (section.size + align - 1) / align * align;
            const std::uint64_t next = i + 1 < raw_sections.size() ? raw_sections[i + 1].rva : size;
            const std::uint64_t end =
                std::min({section.rva + aligned, static_cast<std::uint64_t>(size), next});
            if (end <= start) {
                continue;
            }
            caves.push_back(Cave{
                base + static_cast<std::uintptr_t>(start), base + static_cast<std::uintptr_t>(end),
                (section.flags & kScnMemExecute) != 0, (section.flags & kScnMemWrite) != 0});
        }
        return caves;
    }
};

std::optional<std::uintptr_t> zero_span(const ProcMem& mem, const RemoteImage::Cave& cave,
                                        const std::size_t needed) {
    const std::uintptr_t start = (cave.start + 15) & ~static_cast<std::uintptr_t>(15);
    if (cave.end <= start) {
        return std::nullopt;
    }
    const std::size_t length = cave.end - start;
    if (length < needed || length > 65536) {
        return std::nullopt;
    }
    std::vector<std::byte> bytes(length);
    if (!mem.read(start, bytes)) {
        return std::nullopt;
    }
    for (std::size_t offset = 0; offset + needed <= length; offset += 16) {
        bool all_zero = true;
        for (std::size_t i = 0; i < needed; ++i) {
            if (bytes[offset + i] != std::byte{0}) {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            return start + offset;
        }
    }
    return std::nullopt;
}

bool contains_span(const Mapping& mapping, const std::uintptr_t addr, const std::size_t count) {
    return addr >= mapping.start && addr - mapping.start <= mapping.size() &&
           count <= mapping.size() - (addr - mapping.start);
}

std::expected<std::pair<std::uintptr_t, std::uintptr_t>, std::string> find_caves(
    const ProcMem& mem, const std::vector<Mapping>& maps) {
    std::vector<RemoteImage::Cave> caves;
    for (const std::string_view name : {"kernel32.dll", "ntdll.dll"}) {
        const Mapping* module = find_module_base(maps, name);
        if (module == nullptr) {
            continue;
        }
        const auto image = RemoteImage::open(mem, module->start);
        if (!image) {
            continue;
        }
        const auto found = image->caves();
        if (!found) {
            continue;
        }
        caves.insert(caves.end(), found->begin(), found->end());
    }
    std::optional<std::uintptr_t> exec;
    for (const auto& cave : caves) {
        if (!cave.exec) {
            continue;
        }
        if (const auto span = zero_span(mem, cave, kStubBudget); span) {
            exec = *span;
            break;
        }
    }
    if (!exec) {
        return std::unexpected("No unused executable PE padding for the loader stub");
    }
    std::optional<std::uintptr_t> data;
    for (const auto& cave : caves) {
        if (!cave.write) {
            continue;
        }
        if (const auto span = zero_span(mem, cave, kDataSize); span) {
            if (*span < *exec + kStubBudget && *exec < *span + kDataSize) {
                continue;
            }
            data = *span;
            break;
        }
    }
    if (!data) {
        return std::unexpected("No unused writable PE padding for the loader command block");
    }
    const bool exec_ok = std::any_of(maps.begin(), maps.end(), [&](const Mapping& mapping) {
        return contains_span(mapping, *exec, kStubBudget) && mapping.executable();
    });
    const bool data_ok = std::any_of(maps.begin(), maps.end(), [&](const Mapping& mapping) {
        return contains_span(mapping, *data, kDataSize) && mapping.writable();
    });
    if (!exec_ok || !data_ok) {
        return std::unexpected("PE padding permissions do not match the actual mappings");
    }
    return std::pair{*exec, *data};
}

std::expected<std::uintptr_t, std::string> export_from(
    const ProcMem& mem, const std::vector<Mapping>& maps,
    const std::initializer_list<std::string_view> modules, const std::string_view symbol) {
    for (const auto name : modules) {
        const Mapping* module = find_module_base(maps, name);
        if (module == nullptr) {
            continue;
        }
        const auto address = find_pe_export(mem, module->start, symbol);
        if (address) {
            return *address;
        }
    }
    std::string names;
    for (const auto name : modules) {
        if (!names.empty()) {
            names += " or ";
        }
        names += name;
    }
    return std::unexpected(std::string(symbol) + " is not exported by " + names);
}

std::expected<std::uintptr_t, std::string> export_kernel32(const ProcMem& mem,
                                                           const std::vector<Mapping>& maps,
                                                           const std::string_view symbol) {
    return export_from(mem, maps, {"kernel32.dll"}, symbol);
}

std::expected<std::uint64_t, std::string> place(
    const FileImage& file, const ProcMem& mem, const Caller& caller, const std::uint64_t base,
    const std::uintptr_t scratch, const std::uintptr_t virtual_alloc,
    const std::uintptr_t virtual_protect, const std::uintptr_t load_library,
    const std::uintptr_t get_proc, const std::uintptr_t tls_alloc, const std::uintptr_t tls_set,
    const std::uintptr_t add_table) {
    auto image_opt = file.build();
    if (!image_opt) {
        return std::unexpected(image_opt.error());
    }
    auto& image = *image_opt;
    const std::uint64_t delta = base - file.image_base;
    if (auto err = file.relocate(image, delta); !err) {
        return std::unexpected(err.error());
    }
    if (auto err = file.resolve_imports(image, mem, caller, scratch, load_library, get_proc);
        !err) {
        return std::unexpected(err.error());
    }
    const auto tls_opt = file.tls(image, base);
    if (!tls_opt) {
        return std::unexpected(tls_opt.error());
    }
    if (*tls_opt) {
        const auto& tls = **tls_opt;
        const auto index_result = caller.call(tls_alloc, {0, 0, 0, 0});
        if (!index_result) {
            return std::unexpected(index_result.error());
        }
        const std::uint32_t index = static_cast<std::uint32_t>(*index_result);
        if (index == 0xffff'ffffU) {
            return std::unexpected("TlsAlloc failed");
        }
        if (auto err = put_u32(image, tls.index_rva, index); !err) {
            return std::unexpected(err.error());
        }
        const std::size_t total = tls.template_data.size() + tls.zero;
        if (total > 0) {
            const auto block_result =
                caller.call(virtual_alloc, {0, total, kMemCommitReserve, kPageReadWrite});
            if (!block_result) {
                return std::unexpected(block_result.error());
            }
            if (*block_result == 0) {
                return std::unexpected("VirtualAlloc failed for the TLS block");
            }
            if (auto err = mem.write(static_cast<std::uintptr_t>(*block_result),
                                     std::as_bytes(std::span(tls.template_data)));
                !err) {
                return std::unexpected(err.error());
            }
            const auto set_result = caller.call(tls_set, {index, *block_result, 0, 0});
            if (!set_result) {
                return std::unexpected(set_result.error());
            }
            if (*set_result == 0) {
                return std::unexpected("TlsSetValue failed");
            }
        }
    }

    if (auto err = mem.write(static_cast<std::uintptr_t>(base), std::as_bytes(std::span(image)));
        !err) {
        return std::unexpected(err.error());
    }
    if (auto err = file.protect(caller, base, virtual_protect); !err) {
        return std::unexpected(err.error());
    }

    if (*tls_opt) {
        for (const auto callback : (**tls_opt).callbacks) {
            // TLS callbacks return void.
            (void)caller.call(static_cast<std::uintptr_t>(callback), {base, 1, 0, 0});
        }
    }
    if (file.exception) {
        const auto [rva, length] = *file.exception;
        const std::uint64_t count = length / 12;
        if (count > 0) {
            // Unwind registration is best effort. The image still runs if
            // this Wine build lacks the export.
            (void)caller.call(add_table, {base + rva, count, base, 0});
        }
    }

    const auto entry_result =
        caller.call(static_cast<std::uintptr_t>(base + file.entry), {base, 1, 0, 0});
    if (!entry_result) {
        return std::unexpected(entry_result.error());
    }
    if (static_cast<std::uint32_t>(*entry_result) == 0) {
        return std::unexpected("DllMain returned FALSE");
    }
    return base;
}

std::expected<void, std::string> validate_dll_bytes(const std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z') {
        return std::unexpected("DLL has no DOS header");
    }
    const auto offset_opt = u32_at(bytes, 60);
    if (!offset_opt) {
        return std::unexpected("DLL has an invalid PE offset");
    }
    const std::size_t offset = *offset_opt;
    if (offset > bytes.size() || bytes.size() - offset < 26) {
        return std::unexpected("DLL has an invalid PE offset");
    }
    const auto pe = bytes.subspan(offset, 26);
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0 || pe[4] != 0x64 ||
        pe[5] != 0x86 || pe[24] != 0x0b || pe[25] != 0x02 ||
        (static_cast<std::uint16_t>(pe[22] | (pe[23] << 8)) & 0x2000) == 0) {
        return std::unexpected("Expected an x86-64 Windows DLL");
    }
    return {};
}

std::expected<std::vector<std::uint8_t>, std::string> read_dll_file(const std::string& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return std::unexpected(path + ": " + ec.message());
    }
    if (size > kMaxDllBytes) {
        return std::unexpected(path + ": DLL exceeds the 64 MiB size limit");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::unexpected(path + ": cannot open DLL");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty()) {
        input.read(reinterpret_cast<char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        if (!input || static_cast<std::size_t>(input.gcount()) != bytes.size()) {
            return std::unexpected(path + ": short read");
        }
    }
    return bytes;
}

}  // namespace

std::expected<void, std::string> inject_dll_via_manual_map(const pid_t pid,
                                                           const std::string& linux_dll_path) {
    const auto bytes_opt = read_dll_file(linux_dll_path);
    if (!bytes_opt) {
        return std::unexpected(bytes_opt.error());
    }
    if (auto err = validate_dll_bytes(*bytes_opt); !err) {
        return std::unexpected(err.error());
    }
    const auto file_opt = FileImage::parse(*bytes_opt);
    if (!file_opt) {
        return std::unexpected(file_opt.error());
    }
    const FileImage& file = *file_opt;

    auto mem_opt = ProcMem::open(pid);
    if (!mem_opt) {
        return std::unexpected(mem_opt.error());
    }
    const ProcMem& mem = *mem_opt;
    auto maps_opt = parse_maps(pid);
    if (!maps_opt) {
        return std::unexpected(maps_opt.error());
    }
    const std::vector<Mapping>& maps = *maps_opt;

    const auto hook = find_process_iat(mem, maps);
    if (!hook) {
        return std::unexpected(
            "Could not find a kernel32/user32 import in the game to transfer control");
    }
    const Mapping* original_map = find_mapping(maps, hook->iat.original);
    if (original_map == nullptr || !original_map->executable()) {
        return std::unexpected("Original IAT target is not executable");
    }
    debug("Manual-map hook " + hook->function + " in " + hook->owner + " slot " +
          hex_addr(hook->iat.slot) + " original " + hex_addr(hook->iat.original));

    const auto caves_opt = find_caves(mem, maps);
    if (!caves_opt) {
        return std::unexpected(caves_opt.error());
    }
    const auto [exec, data] = *caves_opt;
    const auto code = build_stub(data);
    if (code.size() > kStubBudget) {
        return std::unexpected("Loader stub exceeds its reserved space");
    }

    // Zero the command block, then publish the original target once.
    std::vector<std::byte> zeros(kDataSize, std::byte{0});
    if (auto err = mem.write(data, zeros); !err) {
        return std::unexpected(err.error());
    }
    if (auto err = mem.write_value<std::uint64_t>(data + kDataOriginal, hook->iat.original); !err) {
        return std::unexpected(err.error());
    }
    if (auto err = mem.write(exec, std::as_bytes(std::span(code))); !err) {
        return std::unexpected(err.error());
    }

    // Establish rollback before the hook is live: a partial write still takes
    // this path and restores the import slot.
    Restore restore(mem, hook->iat.slot, hook->iat.original, exec);
    if (auto err = mem.write_value<std::uint64_t>(hook->iat.slot, exec); !err) {
        return std::unexpected(err.error());
    }

    const Caller caller{&mem, data, std::chrono::steady_clock::now() + kMapTimeout};
    const auto virtual_alloc = export_kernel32(mem, maps, "VirtualAlloc");
    if (!virtual_alloc) {
        return std::unexpected(virtual_alloc.error());
    }
    const auto virtual_free = export_kernel32(mem, maps, "VirtualFree");
    if (!virtual_free) {
        return std::unexpected(virtual_free.error());
    }
    const auto virtual_protect = export_kernel32(mem, maps, "VirtualProtect");
    if (!virtual_protect) {
        return std::unexpected(virtual_protect.error());
    }
    const auto load_library = export_kernel32(mem, maps, "LoadLibraryA");
    if (!load_library) {
        return std::unexpected(load_library.error());
    }
    const auto get_proc = export_kernel32(mem, maps, "GetProcAddress");
    if (!get_proc) {
        return std::unexpected(get_proc.error());
    }
    const auto tls_alloc = export_kernel32(mem, maps, "TlsAlloc");
    if (!tls_alloc) {
        return std::unexpected(tls_alloc.error());
    }
    const auto tls_set = export_kernel32(mem, maps, "TlsSetValue");
    if (!tls_set) {
        return std::unexpected(tls_set.error());
    }
    const auto add_table =
        export_from(mem, maps, {"kernel32.dll", "ntdll.dll"}, "RtlAddFunctionTable");
    if (!add_table) {
        return std::unexpected(add_table.error());
    }

    const auto base_result =
        caller.call(*virtual_alloc, {0, file.size, kMemCommitReserve, kPageExecuteReadWrite});
    if (!base_result) {
        return std::unexpected(base_result.error());
    }
    const std::uint64_t base = *base_result;
    if (base == 0) {
        return std::unexpected("VirtualAlloc failed for the image");
    }
    const auto scratch_result =
        caller.call(*virtual_alloc, {0, kScratchSize, kMemCommitReserve, kPageReadWrite});
    if (!scratch_result) {
        (void)caller.call(*virtual_free, {base, 0, kMemRelease, 0});
        return std::unexpected(scratch_result.error());
    }
    const std::uintptr_t scratch = static_cast<std::uintptr_t>(*scratch_result);
    if (scratch == 0) {
        (void)caller.call(*virtual_free, {base, 0, kMemRelease, 0});
        return std::unexpected("VirtualAlloc failed for the import scratch buffer");
    }

    const auto result = place(file, mem, caller, base, scratch, *virtual_alloc, *virtual_protect,
                              *load_library, *get_proc, *tls_alloc, *tls_set, *add_table);
    (void)caller.call(*virtual_free, {scratch, 0, kMemRelease, 0});
    if (!result) {
        (void)caller.call(*virtual_free, {base, 0, kMemRelease, 0});
    }
    restore.restore_now();
    if (!result) {
        return std::unexpected(result.error());
    }
    debug("Manual-mapped " + linux_dll_path + " at " + hex_addr(*result) + " via " +
          hook->function + " IAT in " + hook->owner + " slot " + hex_addr(hook->iat.slot) +
          " -> stub " + hex_addr(exec));
    return {};
}

}  // namespace proton_inject
