#include <httpp.h>


int main() {
    httpp::path("notes.txt").write_text("remember the milk\n"); // a small file to send

    httpp::response res = httpp::request("http://127.0.0.1:8000/upload")
                              .field("title", "shopping")
                              .file("doc", httpp::path("notes.txt"))
                              .run();
    httpp::print(res.status, "\n", res.body);
}
