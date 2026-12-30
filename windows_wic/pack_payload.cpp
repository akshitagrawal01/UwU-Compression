// Build tool: pack_payload.exe <out> <file>...  Packs the files that UwU-Setup.exe installs.
#include "uwu_payload.hpp"

#include <cstdio>

int wmain(int argc, wchar_t** argv) {
    std::vector<uwu::PayloadFile> files, back;
    std::wstring err;
    for (int i = 2; i < argc; ++i) {
        uwu::PayloadFile f;
        f.name = uwu::name_of(argv[i]);
        if (f.name == L"LICENSE") f.name = L"LICENSE.txt";
        if (!uwu::read_file(argv[i], f.data, err)) { std::fwprintf(stderr, L"%ls: %ls\n", argv[i], err.c_str()); return 1; }
        files.push_back(std::move(f));
    }
    uwu::Bytes out;
    if (files.empty() || !uwu::payload_pack(files, out) || !uwu::payload_unpack(out.data(), out.size(), back) || back.size() != files.size()) {
        std::fwprintf(stderr, L"packing failed\n");
        return 1;
    }
    for (size_t i = 0; i < files.size(); ++i) if (back[i].data != files[i].data) return 1;
    if (!uwu::write_file_safe(argv[1], out.data(), out.size(), true, err)) { std::fwprintf(stderr, L"%ls\n", err.c_str()); return 1; }
    std::wprintf(L"%zu files, %zu bytes packed\n", files.size(), out.size());
    return 0;
}
