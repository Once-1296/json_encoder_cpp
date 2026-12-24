// Encodes one staging chunk and prints what came out.
//   json_encoder_cpp-example <chunk.jsonl[.gz]> <segments-dir>
#include "json_encoder_cpp/json_encoder_cpp.hpp"

#include <iostream>

int main(int argc, char** argv)
{
    if (argc != 3) {
        std::cerr << "usage: " << argv[0] << " <chunk.jsonl[.gz]> <segments-dir>\n";
        return 64;
    }
    const json_encoder_cpp::Options opts;
    const auto r = json_encoder_cpp::encode_chunk(argv[1], argv[2], 0, opts, nullptr);
    std::cout << r.profile << ": " << r.rows << " rows (" << r.bad_lines << " bad) -> " << r.segments.size()
              << " segment(s), " << r.raw_bytes << " raw bytes -> " << r.out_bytes << " bytes\n";
    for (const auto& s : r.segments) {
        std::cout << "  " << s.string() << '\n';
    }
}
