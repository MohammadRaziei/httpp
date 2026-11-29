#include <httpp.h>


int main() {
    httpp::download_result result = httpp::download("http://127.0.0.1:8000/hello/world", "hello.txt").run();
    httpp::print(result.status);  // 200; hello.txt now holds "hello world"
}
