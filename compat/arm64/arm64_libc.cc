// The arm64 libc.so image and the main program's headers (arm64_libc.h,
// docs/arm64.md "libc.so and the debug map").
//
// The libc image is an ET_DYN object linked at 0, laid out as a linker would:
// the ELF and program headers, a SysV hash, the dynamic symbols and strings
// and the dynamic section in the first pages, then the thunks from a page
// boundary, so the code pages hold only code. The dynamic section's
// addresses are relative to the load address, as in any shared object (bionic
// does not relocate them in memory either).
#include "gesher/arm64_libc.h"

#include <elf.h>

#include <cstdlib>
#include <cstring>

namespace gesher::arm64 {
namespace {

constexpr size_t kPage = 4096;
constexpr int kLibcProgramHeaders = 2;
constexpr int kLibcDynamicEntries = 7;

constexpr uint32_t kRet = 0xd65f03c0u;      // ret
constexpr uint32_t kBrk = 0xd4200000u;      // brk #0
constexpr uint32_t kLdrX16 = 0x58000050u;   // ldr x16, #8
constexpr uint32_t kBrX16 = 0xd61f0200u;    // br x16

size_t Align(size_t value, size_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

uint32_t SysvHash(const char* name) {
  uint32_t h = 0;
  for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0; ++p) {
    h = (h << 4) + *p;
    const uint32_t g = h & 0xf0000000u;
    if (g != 0) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

template <typename T>
void Put(uint8_t* out, size_t offset, const T& value) {
  std::memcpy(out + offset, &value, sizeof(value));
}

struct Layout {
  size_t phoff, hash, hash_size, nbucket, dynsym, dynstr, dynstr_size, dynamic, text, text_size, size;
};

Layout LibcLayout(const std::vector<LibcFunction>& functions) {
  Layout l{};
  const size_t symbols = functions.size() + 1;  // index 0 is STN_UNDEF
  l.dynstr_size = 1 + sizeof(kLibcSoname);
  for (const LibcFunction& f : functions) l.dynstr_size += f.name.size() + 1;
  l.nbucket = functions.empty() ? 1 : functions.size();
  size_t offset = sizeof(Elf64_Ehdr);
  l.phoff = offset;
  offset += kLibcProgramHeaders * sizeof(Elf64_Phdr);
  l.hash = offset = Align(offset, 8);
  l.hash_size = (2 + l.nbucket + symbols) * sizeof(uint32_t);
  offset += l.hash_size;
  l.dynsym = offset = Align(offset, 8);
  offset += symbols * sizeof(Elf64_Sym);
  l.dynstr = offset;
  offset += l.dynstr_size;
  l.dynamic = offset = Align(offset, 8);
  offset += kLibcDynamicEntries * sizeof(Elf64_Dyn);
  l.text = offset = Align(offset, kPage);
  size_t thunks = 0;
  for (const LibcFunction& f : functions) thunks += f.alias < 0 ? 1 : 0;
  l.text_size = thunks * kLibcThunkSize;
  l.size = Align(offset + l.text_size, kPage);
  return l;
}

void PutElfHeader(uint8_t* out, size_t phoff, size_t phnum) {
  Elf64_Ehdr ehdr = {};
  std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
  ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
  ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  ehdr.e_ident[EI_OSABI] = ELFOSABI_NONE;
  ehdr.e_type = ET_DYN;
  ehdr.e_machine = EM_AARCH64;
  ehdr.e_version = EV_CURRENT;
  ehdr.e_phoff = phoff;
  ehdr.e_ehsize = sizeof(Elf64_Ehdr);
  ehdr.e_phentsize = sizeof(Elf64_Phdr);
  ehdr.e_phnum = static_cast<Elf64_Half>(phnum);
  ehdr.e_shentsize = sizeof(Elf64_Shdr);
  Put(out, 0, ehdr);
}

Elf64_Phdr Segment(uint32_t type, uint32_t flags, size_t offset, size_t size, size_t align) {
  Elf64_Phdr p = {};
  p.p_type = type;
  p.p_flags = flags;
  p.p_offset = p.p_vaddr = p.p_paddr = offset;
  p.p_filesz = p.p_memsz = size;
  p.p_align = align;
  return p;
}

}  // namespace

size_t LibcImageSize(const std::vector<LibcFunction>& functions) { return LibcLayout(functions).size; }

void BuildLibcImage(const std::vector<LibcFunction>& functions, uint8_t* out,
                    size_t* text_offset, size_t* text_size, std::vector<size_t>* entries) {
  const Layout l = LibcLayout(functions);
  std::memset(out, 0, l.size);
  PutElfHeader(out, l.phoff, kLibcProgramHeaders);
  // One segment for all of it, read and execute, as the code pages are; the
  // headers and tables before the code are read the same way.
  Put(out, l.phoff, Segment(PT_LOAD, PF_R | PF_X, 0, l.size, kPage));
  Put(out, l.phoff + sizeof(Elf64_Phdr),
      Segment(PT_DYNAMIC, PF_R, l.dynamic, kLibcDynamicEntries * sizeof(Elf64_Dyn), 8));

  // Strings: the soname, then each name.
  size_t str = l.dynstr + 1;
  const size_t soname = str - l.dynstr;
  std::memcpy(out + str, kLibcSoname, sizeof(kLibcSoname));
  str += sizeof(kLibcSoname);

  const uint32_t symbols = static_cast<uint32_t>(functions.size() + 1);
  auto* hash = reinterpret_cast<uint32_t*>(out + l.hash);
  hash[0] = static_cast<uint32_t>(l.nbucket);
  hash[1] = symbols;
  uint32_t* buckets = hash + 2;
  uint32_t* chain = buckets + l.nbucket;
  entries->assign(functions.size(), 0);
  size_t next_thunk = l.text;
  for (uint32_t i = 1; i < symbols; ++i) {
    const LibcFunction& f = functions[i - 1];
    Elf64_Sym sym = {};
    sym.st_name = static_cast<Elf64_Word>(str - l.dynstr);
    std::memcpy(out + str, f.name.c_str(), f.name.size() + 1);
    str += f.name.size() + 1;
    sym.st_info = static_cast<unsigned char>((STB_GLOBAL << 4) | STT_FUNC);
    sym.st_shndx = 1;  // any defined section: the image has no section headers
    const bool alias = f.alias >= 0 && static_cast<size_t>(f.alias) < i - 1;
    sym.st_value = alias ? (*entries)[f.alias] : next_thunk;
    sym.st_size = kLibcThunkSize;
    (*entries)[i - 1] = sym.st_value;
    Put(out, l.dynsym + i * sizeof(Elf64_Sym), sym);
    // Each bucket's chain, newest first.
    const uint32_t b = SysvHash(f.name.c_str()) % l.nbucket;
    chain[i] = buckets[b];
    buckets[b] = i;

    if (alias) continue;
    const size_t at = sym.st_value;
    next_thunk += kLibcThunkSize;
    if (f.svc != 0) {
      Put(out, at, f.svc);
      Put(out, at + 4, kRet);
      for (size_t w = 8; w < kLibcThunkSize; w += 4) Put(out, at + w, kBrk);
    } else {
      Put(out, at, kLdrX16);
      Put(out, at + 4, kBrX16);
      Put(out, at + 8, f.target);
      for (size_t w = 16; w < kLibcThunkSize; w += 4) Put(out, at + w, kBrk);
    }
  }

  const Elf64_Dyn dynamic_entries[kLibcDynamicEntries] = {
      {DT_SONAME, {soname}},
      {DT_HASH, {l.hash}},
      {DT_STRTAB, {l.dynstr}},
      {DT_SYMTAB, {l.dynsym}},
      {DT_STRSZ, {l.dynstr_size}},
      {DT_SYMENT, {sizeof(Elf64_Sym)}},
      {DT_NULL, {0}},
  };
  std::memcpy(out + l.dynamic, dynamic_entries, sizeof(dynamic_entries));
  *text_offset = l.text;
  *text_size = l.text_size;
}

void BuildProgramImage(uint8_t* out, uint64_t r_debug, size_t* phdr_offset, size_t* ret_offset) {
  std::memset(out, 0, kProgramImageSize);
  const size_t phoff = sizeof(Elf64_Ehdr);
  const size_t phsize = kProgramPhnum * sizeof(Elf64_Phdr);
  const size_t dynamic = Align(phoff + phsize, 16);
  const size_t ret = kProgramImageSize - 4;
  PutElfHeader(out, phoff, kProgramPhnum);
  Put(out, phoff, Segment(PT_PHDR, PF_R, phoff, phsize, 8));
  Put(out, phoff + sizeof(Elf64_Phdr), Segment(PT_LOAD, PF_R | PF_X, 0, kProgramImageSize, kPage));
  Put(out, phoff + 2 * sizeof(Elf64_Phdr), Segment(PT_DYNAMIC, PF_R, dynamic, 2 * sizeof(Elf64_Dyn), 8));
  const Elf64_Dyn entries[2] = {{DT_DEBUG, {r_debug}}, {DT_NULL, {0}}};
  std::memcpy(out + dynamic, entries, sizeof(entries));
  Put(out, ret, kRet);
  if (dynamic + sizeof(entries) > ret) std::abort();
  *phdr_offset = phoff;
  *ret_offset = ret;
}

}  // namespace gesher::arm64
