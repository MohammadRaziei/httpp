#include "utest/utest.h"
#include "httpp/path.hpp"

#include <string>

using httpp::path;
using httpp::temp_path;
using reader = httpp::path::reader;

UTEST(path_reader, a_regular_file_reports_its_size_and_reads_at_any_offset) {
    temp_path area("httpp_path_reader_");
    const path f = area / "f.bin";
    f.write_text("0123456789");
    reader h;
    ASSERT_TRUE(h.open(f));
    ASSERT_TRUE(h.is_open());
    ASSERT_TRUE(h.size() == 10);
    char buf[16] = {};
    ASSERT_TRUE(h.read_at(3, buf, 4) == 4);
    ASSERT_TRUE(std::string(buf, 4) == "3456");
    // Out of order and repeated: each read carries its own offset.
    ASSERT_TRUE(h.read_at(0, buf, 2) == 2);
    ASSERT_TRUE(std::string(buf, 2) == "01");
    ASSERT_TRUE(h.read_at(3, buf, 4) == 4);
    ASSERT_TRUE(std::string(buf, 4) == "3456");
}

UTEST(path_reader, a_read_near_the_end_is_short_and_past_the_end_is_zero) {
    temp_path area("httpp_path_reader_");
    const path f = area / "f.bin";
    f.write_text("abcdef");
    reader h;
    ASSERT_TRUE(h.open(f));
    char buf[16] = {};
    ASSERT_TRUE(h.read_at(4, buf, 10) == 2);
    ASSERT_TRUE(std::string(buf, 2) == "ef");
    ASSERT_TRUE(h.read_at(6, buf, 10) == 0);
    ASSERT_TRUE(h.read_at(100, buf, 10) == 0);
}

UTEST(path_reader, a_missing_file_and_a_directory_do_not_open) {
    temp_path area("httpp_path_reader_");
    reader h;
    ASSERT_FALSE(h.open(area / "nope"));
    ASSERT_FALSE(h.is_open());
    const path d = area / "dir";
    ASSERT_TRUE(d.mkdir());
    ASSERT_FALSE(h.open(d));
    ASSERT_FALSE(h.is_open());
}

UTEST(path_reader, an_empty_file_opens_with_size_zero) {
    temp_path area("httpp_path_reader_");
    const path f = area / "empty";
    f.write_text("");
    reader h;
    ASSERT_TRUE(h.open(f));
    ASSERT_TRUE(h.size() == 0);
    char c;
    ASSERT_TRUE(h.read_at(0, &c, 1) == 0);
}

UTEST(path_reader, the_handle_keeps_reading_the_file_it_opened_after_the_path_is_removed) {
    temp_path area("httpp_path_reader_");
    const path f = area / "gone.bin";
    f.write_text("still here");
    reader h;
    ASSERT_TRUE(h.open(f));
    ASSERT_TRUE(f.unlink()); // POSIX always allows it; Windows allows it because of FILE_SHARE_DELETE
    char buf[16] = {};
    ASSERT_TRUE(h.read_at(0, buf, 10) == 10);
    ASSERT_TRUE(std::string(buf, 10) == "still here");
}

UTEST(path_reader, a_moved_handle_keeps_the_file_and_the_source_is_closed) {
    temp_path area("httpp_path_reader_");
    const path f = area / "m.bin";
    f.write_text("xyz");
    reader a;
    ASSERT_TRUE(a.open(f));
    reader b(std::move(a));
    ASSERT_FALSE(a.is_open());
    ASSERT_TRUE(b.is_open());
    ASSERT_TRUE(b.size() == 3);
    b.close();
    ASSERT_FALSE(b.is_open());
}
