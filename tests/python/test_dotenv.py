"""httpp.dotenv: the Python side of httpp::dotenv (ADR-0129, ADR-0134). The syntax is read by the C++ code; these tests check the binding and what it adds:
os.environ is brought up to date (C++ changes the process environment, and os.environ is a copy Python took when it started)."""

import os
from pathlib import Path

import pytest

from httpp import dotenv


@pytest.fixture(autouse=True)
def clean_variables():
    """Whatever a test set with a HTTPP_TEST_DOTENV_ name is gone after it."""
    yield
    for key in [k for k in os.environ if k.startswith("HTTPP_TEST_DOTENV_")]:
        del os.environ[key]


def test_parse_reads_the_syntax_and_keeps_the_order():
    got = dotenv.parse(
        "# a comment\n\nA=1\n  B = two  \nexport C=3\nD=\nE=a#b\nF=one # comment\nG='lit $A ${A}'\nH=\"x\\ty\\n\"\nI=${A}${B}\nJ=${HTTPP_TEST_DOTENV_NONE:-fallback}\n"
    )
    assert list(got) == list("ABCDEFGHIJ")
    assert got["A"] == "1" and got["B"] == "two" and got["C"] == "3" and got["D"] == ""
    assert got["E"] == "a#b" and got["F"] == "one"
    assert got["G"] == "lit $A ${A}" and got["H"] == "x\ty\n"
    assert got["I"] == "1two" and got["J"] == "fallback"


def test_parse_takes_bytes_and_non_ascii_text():
    assert dotenv.parse("N=café\n") == {"N": "café"}
    assert dotenv.parse("N=café\n".encode()) == {"N": "café"}
    assert dotenv.parse(b"\xef\xbb\xbfA=1\r\nB=2\r\n") == {"A": "1", "B": "2"}  # a BOM and CRLF


@pytest.mark.parametrize("text, line", [("A=1\nJUSTAKEY\n", 2), ("=v\n", 1), ("1A=x\n", 1), ("A='open\n", 1), ("A=\"open\n", 1), ("\nA=${OPEN\n", 2), ("A='v' junk\n", 1)])
def test_a_malformed_line_is_a_value_error_that_names_the_line(text, line):
    with pytest.raises(ValueError, match=rf"^line {line}: "):
        dotenv.parse(text)


def test_apply_sets_the_process_environment_and_os_environ():
    os.environ["HTTPP_TEST_DOTENV_KEPT"] = "from env"
    os.environ.pop("HTTPP_TEST_DOTENV_NEW", None)
    count = dotenv.apply("HTTPP_TEST_DOTENV_NEW=fresh\nHTTPP_TEST_DOTENV_KEPT=from file\n")
    assert count == 1
    assert os.environ["HTTPP_TEST_DOTENV_NEW"] == "fresh" and os.getenv("HTTPP_TEST_DOTENV_NEW") == "fresh"  # visible to Python code
    assert os.environ["HTTPP_TEST_DOTENV_KEPT"] == "from env"  # already set: kept


def test_apply_with_override_lets_the_file_win():
    os.environ["HTTPP_TEST_DOTENV_KEPT"] = "from env"
    assert dotenv.apply("HTTPP_TEST_DOTENV_KEPT=from file\n", override=True) == 1
    assert os.environ["HTTPP_TEST_DOTENV_KEPT"] == "from file"


def test_a_variable_has_one_value_for_the_whole_file():
    os.environ["HTTPP_TEST_DOTENV_BASE"] = "env"
    text = "HTTPP_TEST_DOTENV_BASE=file\nHTTPP_TEST_DOTENV_DERIVED=${HTTPP_TEST_DOTENV_BASE}/x\n"
    dotenv.apply(text)
    assert os.environ["HTTPP_TEST_DOTENV_DERIVED"] == "env/x"
    del os.environ["HTTPP_TEST_DOTENV_DERIVED"]
    dotenv.apply(text, override=True)
    assert os.environ["HTTPP_TEST_DOTENV_DERIVED"] == "file/x"


def test_nothing_is_applied_when_a_line_is_malformed():
    with pytest.raises(ValueError):
        dotenv.apply("HTTPP_TEST_DOTENV_FIRST=1\nbroken line\n")
    assert "HTTPP_TEST_DOTENV_FIRST" not in os.environ


def test_load_reads_a_file_says_false_for_a_missing_one_and_names_the_file_in_an_error(tmp_path):
    assert dotenv.load(tmp_path / "none.env") is False
    (tmp_path / "a.env").write_text("HTTPP_TEST_DOTENV_LOADED=yes\n")
    assert dotenv.load(str(tmp_path / "a.env")) is True  # a str and a Path both work
    assert os.environ["HTTPP_TEST_DOTENV_LOADED"] == "yes"
    (tmp_path / "bad.env").write_text("not an assignment\n")
    with pytest.raises(ValueError) as caught:
        dotenv.load(tmp_path / "bad.env")
    assert str(tmp_path / "bad.env") in str(caught.value) and "line 1" in str(caught.value)


def test_find_walks_up_and_gives_none_when_there_is_no_file(tmp_path):
    deep = tmp_path / "a" / "b"
    deep.mkdir(parents=True)
    assert dotenv.find(deep, ".httpp_no_such_dotenv_name") is None
    (tmp_path / "a" / ".httpp_dotenv_test").write_text("X=1\n")
    assert dotenv.find(deep, ".httpp_dotenv_test") == tmp_path / "a" / ".httpp_dotenv_test"
    (deep / ".httpp_dotenv_test").write_text("X=2\n")
    found = dotenv.find(deep, ".httpp_dotenv_test")
    assert isinstance(found, Path) and found == deep / ".httpp_dotenv_test"  # the nearest one
