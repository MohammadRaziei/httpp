#include <httpp/application.hpp>

int main(int argc, char** argv) {
    httpp::application app("myapp", "A small service.");
    app.port(8000);  // the default anyway; --port on the command line changes it

    app.server().get("/hello/{name}", [](const httpp::server_request& req, httpp::response& res) {
        res.body = "hello " + req.path_param("name");
    });
    app.mount(httpp::directory("public"), "/static");  // /static/notes.txt is public/notes.txt

    return app.run(argc, argv);  // reads --host, --port, --ssl-certfile, --log-level, ... and serves until Ctrl+C
}
