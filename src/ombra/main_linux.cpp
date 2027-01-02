// Ombra's engine and its command line on Linux: one program, since a terminal shows what any program prints.
#include "ombra/engine.h"
#include "ombra/util.h"

#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::vector<std::wstring> words;
    for (int i = 0; i < argc; ++i) words.push_back(ombra::WideFromUtf8(argv[i]));
    std::vector<wchar_t*> pointers;
    for (std::wstring& word : words) pointers.push_back(word.data());
    pointers.push_back(nullptr);
    return RunEngine(argc, pointers.data());
}
