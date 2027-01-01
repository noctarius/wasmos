"""cli: service guest module."""

from wasmos_rules import guest, install


def build(b):
    shared = b.root / "src/shared"
    wap = guest(
        b,
        "cli",
        [
            b.src("cli.c"),
            b.src("cli_file.c"),
            b.src("cli_line.c"),
            b.src("cli_ls_order.c"),
            b.src("cli_path.c"),
            # UTF-8 and column arithmetic of the line editor's erase.
            shared / "termline.c",
            shared / "termline_wcwidth.c",
        ],
        # The /examples segments of the default PATH (cli.c, CLI_DEFAULT_PATH).
        flags=[
            "-iquote",
            str(shared),
            f"-DWASMOS_EXAMPLES_VOLUME={b.cfg.flag('WASMOS_EXAMPLES_VOLUME')}",
        ],
    )
    install(b, "system/services/cli.wap", wap)
    install(b, "apps/cli.wap", wap)
    # Read by tests/test_cli.py through the shell's `script` and `source`; they
    # run probes, so they are staged with them.
    install(
        b,
        "/examples/probes/cli_script_smoke.rc",
        b.root / "scripts/cli_script_smoke.rc",
    )
    install(
        b,
        "/examples/probes/cli_source_smoke.rc",
        b.root / "scripts/cli_source_smoke.rc",
    )
    install(b, "/examples/probes/cli_tty_wait.rc", b.root / "scripts/cli_tty_wait.rc")
