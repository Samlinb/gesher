// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// One canonical image for the Windows ELF loader and the authority-owned
// immutable system view. This is Gesher's existing ELF identity, not AOSP code.
namespace gesher::system_linker::image {
inline constexpr wchar_t kRuntimeLeaf[] = L".gesher-linker64";
inline constexpr char kNoteName[] = "Gesher";
inline constexpr char kNoteText[] =
    "Gesher ELF loader: the dynamic linker of this process, part of Gesher's runtime. "
    "It loads x86-64 ELF natively. Not a program: exec of /system/bin/linker64 runs the "
    "program named after it.";
inline constexpr char kComment[] = "Gesher ELF loader";
inline constexpr uint32_t kNoteType = 1;

inline void Put16(std::string* out, size_t offset, uint16_t v) {
  for (int i = 0; i < 2; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
inline void Put32(std::string* out, size_t offset, uint32_t v) {
  for (int i = 0; i < 4; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
inline void Put64(std::string* out, size_t offset, uint64_t v) {
  for (int i = 0; i < 8; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
inline size_t Align(std::string* out, size_t align) {
  while (out->size() % align != 0) out->push_back('\0');
  return out->size();
}

inline std::string BuildImage() {
  constexpr size_t kEhdr = 64, kPhdr = 56, kShdr = 64;
  constexpr int kPhnum = 3, kShnum = 4;
  std::string out(kEhdr + kPhnum * kPhdr, '\0');

  // .note.gesher: namesz, descsz, type, name and text, each padded to 4.
  const size_t note = Align(&out, 4);
  out.append(12, '\0');
  Put32(&out, note, sizeof(kNoteName));
  Put32(&out, note + 4, sizeof(kNoteText));
  Put32(&out, note + 8, kNoteType);
  out.append(kNoteName, sizeof(kNoteName));
  Align(&out, 4);
  out.append(kNoteText, sizeof(kNoteText));
  Align(&out, 4);
  const size_t note_size = out.size() - note;

  const size_t comment = out.size();
  out.append(kComment, sizeof(kComment));

  constexpr char kShstr[] = "\0.note.gesher\0.comment\0.shstrtab";
  const size_t shstrtab = out.size();
  out.append(kShstr, sizeof(kShstr));
  const size_t shoff = Align(&out, 8);
  out.append(kShnum * kShdr, '\0');
  const size_t size = out.size();

  // ELF header: ELF64, little-endian, ET_DYN, EM_X86_64, no entry point.
  std::memcpy(out.data(), "\x7f" "ELF", 4);
  out[4] = 2;  // ELFCLASS64
  out[5] = 1;  // ELFDATA2LSB
  out[6] = 1;  // EV_CURRENT
  Put16(&out, 16, 3);   // ET_DYN
  Put16(&out, 18, 62);  // EM_X86_64
  Put32(&out, 20, 1);   // EV_CURRENT
  Put64(&out, 24, 0);   // e_entry
  Put64(&out, 32, kEhdr);
  Put64(&out, 40, shoff);
  Put16(&out, 52, kEhdr);
  Put16(&out, 54, kPhdr);
  Put16(&out, 56, kPhnum);
  Put16(&out, 58, kShdr);
  Put16(&out, 60, kShnum);
  Put16(&out, 62, 3);  // .shstrtab

  auto phdr = [&](int i, uint32_t type, uint32_t flags, uint64_t offset, uint64_t filesz,
                  uint64_t align) {
    const size_t p = kEhdr + i * kPhdr;
    Put32(&out, p, type);
    Put32(&out, p + 4, flags);
    Put64(&out, p + 8, offset);
    Put64(&out, p + 16, offset);  // p_vaddr: loaded at its file offset
    Put64(&out, p + 24, offset);
    Put64(&out, p + 32, filesz);
    Put64(&out, p + 40, filesz);
    Put64(&out, p + 48, align);
  };
  phdr(0, 1, 4, 0, size, 4096);              // PT_LOAD, R: the whole file, no code
  phdr(1, 4, 4, note, note_size, 4);         // PT_NOTE
  phdr(2, 0x6474e551, 6, 0, 0, 16);          // PT_GNU_STACK, RW

  auto shdr = [&](int i, uint32_t name, uint32_t type, uint64_t flags, uint64_t offset,
                  uint64_t sh_size, uint64_t align, uint64_t entsize) {
    const size_t s = shoff + i * kShdr;
    Put32(&out, s, name);
    Put32(&out, s + 4, type);
    Put64(&out, s + 8, flags);
    Put64(&out, s + 16, (flags & 2) != 0 ? offset : 0);
    Put64(&out, s + 24, offset);
    Put64(&out, s + 32, sh_size);
    Put64(&out, s + 48, align);
    Put64(&out, s + 56, entsize);
  };
  shdr(1, 1, 7, 2, note, note_size, 4, 0);                    // .note.gesher: SHT_NOTE, ALLOC
  shdr(2, 14, 1, 0x30, comment, sizeof(kComment), 1, 1);      // .comment: MERGE|STRINGS
  shdr(3, 23, 3, 0, shstrtab, sizeof(kShstr), 1, 0);          // .shstrtab
  return out;
}

}  // namespace gesher::system_linker::image
