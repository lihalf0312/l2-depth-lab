#include "book.hpp"
#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) {
    try {
        if (argc < 3 || std::string_view(argv[1]) != "replay")
            throw std::invalid_argument("usage: l2 replay JOURNAL [--drop-u ID] [--dump]");
        std::optional<depth::Id> drop;
        bool dump = false;
        for (int i = 3; i < argc; ++i) {
            std::string_view key(argv[i]);
            if (key == "--dump") dump = true;
            else if (key == "--drop-u" && i + 1 < argc) {
                std::string_view s(argv[++i]);
                depth::Id value{};
                auto [end, ec] = std::from_chars(s.begin(), s.end(), value);
                if (ec != std::errc{} || end != s.end()) throw std::invalid_argument("invalid ID");
                drop = value;
            } else throw std::invalid_argument("unknown replay option");
        }
        return depth::replay(argv[2],drop,dump);
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
