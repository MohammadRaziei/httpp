import httpp

app = httpp.Server()
app.serve_directory("/static", "public")  # /static/notes.txt is public/notes.txt


@app.get("/hello/{name}")
def hello(name):
    return f"hello {name}"


# The command line is `httpp py run main:app --host 127.0.0.1 --port 8000 --log-level info`;
# running this file directly listens on 127.0.0.1:8000.
if __name__ == "__main__":
    app.listen("127.0.0.1", 8000)
