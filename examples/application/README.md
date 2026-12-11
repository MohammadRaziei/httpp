# application

A server that is a program with a command line: it answers `GET /hello/{name}` and hands out the folder `public` under `/static`, and it reads `--host`, `--port`,
`--ssl-certfile`, `--ssl-keyfile`, `--shutdown-timeout`, `--log-level`, `--no-banner`, `--env-file` and `--help` from the command line. In C++ that is
`httpp::application`; in Python the same options belong to `httpp py run main:app`.

The page that explains it: [https://mohammadraziei.github.io/httpp/docs/server/application/](https://mohammadraziei.github.io/httpp/docs/server/application/)

It needs a folder `public` with some files in it, next to where you run it.

## Run

```bash
python python/main.py                              # Python, on 127.0.0.1:8000
httpp py run python/main:app --port 9000           # Python, with the command line options
```

For C++, build `cpp/main.cpp` like any program that uses httpp (CMake and `httpp::httpp_core`, see the [Install page](https://mohammadraziei.github.io/httpp/docs/install/)) and run the program:

```bash
./application                  # myapp at http://127.0.0.1:8000/
./application --port 9000 --log-level debug
./application --help
```

In another terminal:

```bash
httpp curl http://127.0.0.1:8000/hello/world
httpp curl http://127.0.0.1:8000/static/notes.txt
```

The tests in `tests/python/test_examples.py` run every file here and check what it does.
