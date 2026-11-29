#include <httpp.h>


int main() {
    httpp::client client("127.0.0.1", 8000);
    httpp::response res = client.get("/hello/world");
    httpp::print(res.status, " ", res.body);  // 200 hello world

    // One call with a full URL, no host and port to split:
    httpp::print(httpp::client::fetch("http://127.0.0.1:8000/hello/world").status);
}
