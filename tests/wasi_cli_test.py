"""What psizam-wasi gives a module: its arguments and its environment."""
import argparse
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--wasi", required=True)
parser.add_argument("--wasm", required=True)
args = parser.parse_args()

HOST = {"PSIZAM_HOST_A": "a", "PSIZAM_HOST_B": "b"}


def run(options, module_arguments=(), success=True):
    command = [args.wasi, *options, args.wasm, *module_arguments]
    result = subprocess.run(command, capture_output=True, env=HOST, timeout=90)
    print(" ".join(command), "=>", result.returncode, flush=True)
    print((result.stdout + result.stderr).decode(errors="replace"), flush=True)
    assert (result.returncode == 0) == success, result.stderr
    if not success:
        return None, None
    argv, _, environment = result.stdout.partition(b"\n")

    def strings(text):
        assert text == b"" or text.endswith(b"\0"), text
        return [item.decode() for item in text.split(b"\0")[:-1]]

    return strings(argv), strings(environment)


def environment_of(options):
    return run(options)[1]


host = [name + "=" + value for name, value in HOST.items()]
for backend in ["interpreter", "jit", "jit2"]:
    b = ["--backend=" + backend]

    # Without an option: the host's environment, and the module's path.
    argv, environment = run(b, ["one", "two words"])
    assert argv == [args.wasm, "one", "two words"], argv
    assert sorted(environment) == sorted(host), environment

    # --argv0, in both spellings; the module's own arguments are untouched,
    # also one that looks like an option of the runner.
    assert run(b + ["--argv0", "clang"], ["--env-clear", "x"])[0] == ["clang", "--env-clear", "x"]
    assert run(b + ["--argv0=wasm-ld"])[0] == ["wasm-ld"]
    assert run(b + ["--argv0="])[0] == [""]

    # --env-clear: nothing of the host's.
    assert environment_of(b + ["--env-clear"]) == []

    # --env after --env-clear: exactly what was given, in the order given;
    # a value may hold '=' and may be empty.
    assert environment_of(b + ["--env-clear", "--env", "B=2", "--env=A=x=y", "--env", "C="]) == ["B=2", "A=x=y", "C="]
    # (the order of the two options does not matter)
    assert environment_of(b + ["--env", "B=2", "--env-clear"]) == ["B=2"]

    # --env without --env-clear: added to the host's; a host name that is
    # set takes the new value, and a name set twice the last one.
    environment = environment_of(b + ["--env", "PSIZAM_HOST_A=new", "--env", "N=1", "--env", "N=2"])
    assert sorted(environment) == sorted(["PSIZAM_HOST_A=new", "PSIZAM_HOST_B=b", "N=2"]), environment
    # (a name is matched whole: A does not take PSIZAM_HOST_A's place, nor AB A's)
    assert environment_of(b + ["--env-clear", "--env", "AB=1", "--env", "A=2"]) == ["AB=1", "A=2"]

    # What is refused: no name, no '=', no value at all.
    run(b + ["--env", "=x"], success=False)
    run(b + ["--env", "NOVALUE"], success=False)
    run(b + ["--env=NOVALUE"], success=False)
print("ok")
