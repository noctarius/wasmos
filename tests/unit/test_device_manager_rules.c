/* test_device_manager_rules.c — the udev-flavoured rule-file parser
 * (device_manager_rules.h), which decides which driver .wap the device manager
 * spawns for a boot, block or PCI device.
 *
 * src/services/device_manager/device_manager_rules.c and the libc string.c that
 * supplies strcasecmp are the only sources linked in; the parser is pure text
 * handling over a caller-owned device_manager_state_t, so nothing is stubbed and
 * no rule is ever acted on here.
 *
 * Each case owns its own zeroed state, so the loaders' "clear my kind first"
 * behaviour is exercised only from an empty table -- a second load over a
 * populated state is not covered. The same rule text is fed to every loader in
 * the rejection case, which is how one file feeds all four kinds on target: a
 * line whose SUBSYSTEM does not match the loader being run is skipped silently.
 *
 * The cases report through assert(), not through a failure counter: the first
 * failure aborts the process, and main() prints "ok" only if every case ran to
 * completion. The suite is compiled without -DNDEBUG, which those asserts
 * depend on.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "device_manager_rules.h"

/* A boot rule may carry ENV{MOUNT}, which is how a filesystem with NO backing
 * device gets placed: it names no device, so nothing can be derived from one, and
 * a tmpfs at /home/user is reachable only by being told where it belongs. */
static void test_always_spawn_rule_carries_env_mount(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/home/user\", "
                        "RUN+=\"/init/system/drivers/fs_tmpfs.wap\"\n"
                        "SUBSYSTEM==\"boot\", RUN+=\"system/drivers/ata.wap\"\n";

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    assert(state.always_spawn_rule_count == 2u);
    assert(strcmp(state.always_spawn_rules[0].spawn_path, "/init/system/drivers/fs_tmpfs.wap") ==
           0);
    assert(strcmp(state.always_spawn_rules[0].mount, "/home/user") == 0);
    /* A rule without one carries an EMPTY mount rather than a stale neighbour's:
     * the spawn passes arguments only when there is a mount to pass. */
    assert(state.always_spawn_rules[1].mount[0] == '\0');
}

/* A mount deeper than one segment is the point of holding a path: it is what
 * places a tmpfs inside another mount. */
static void test_always_spawn_mount_may_be_nested(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/wfs/nested\", "
                        "RUN+=\"/init/system/drivers/fs_tmpfs.wap\"\n";

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    assert(state.always_spawn_rule_count == 1u);
    assert(strcmp(state.always_spawn_rules[0].mount, "/wfs/nested") == 0);
}

static void test_always_spawn_rule(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"boot\", ACTION==\"add\", RUN+=\"system/drivers/ata.wap\"\n"
                        "SUBSYSTEM==\"boot\", RUN+=\"system/drivers/keyboard.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    assert(state.always_spawn_rule_count == 2u);
    assert(strcmp(state.always_spawn_rules[0].spawn_path, "system/drivers/ata.wap") == 0);
    assert(strcmp(state.always_spawn_rules[1].spawn_path, "system/drivers/keyboard.wap") == 0);
}

static void test_block_fs_rule(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"block\", ATTR{unit}==\"0\", ENV{MOUNT}=\"/boot\", "
                        "RUN+=\"system/drivers/fs_fat.wap\"\n"
                        "SUBSYSTEM==\"block\", ATTR{unit}==\"1\", ENV{MOUNT}=\"/user\", "
                        "RUN+=\"system/drivers/fs_fat.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_block_fs(&state, rules);
    assert(state.block_fs_rule_count == 2u);
    assert(state.block_fs_rules[0].unit == 0u);
    assert(strcmp(state.block_fs_rules[0].mount, "/boot") == 0);
    assert(strcmp(state.block_fs_rules[0].spawn_path, "system/drivers/fs_fat.wap") == 0);
    assert(state.block_fs_rules[1].unit == 1u);
    assert(strcmp(state.block_fs_rules[1].mount, "/user") == 0);
}

/* Regression: 2026-11-24-devmgr-rule-table-truncation. The PCI and ACPI rule
 * tables held eight rules each and the loaders stopped at the eighth without a
 * word: x86_64's persistent rule set grew a ninth and tenth PCI rule (the
 * virtio GPU's two drivers) and neither ever matched, leaving the display
 * dark with nothing in the log to say why. */
static void test_rule_sets_past_eight_rules_load_whole(void) {
    static device_manager_state_t state;
    static char pci[4096];
    static char acpi[4096];
    size_t pn = 0, an = 0;
    for (int i = 0; i < 10; ++i) {
        pn += (size_t)snprintf(pci + pn,
                               sizeof(pci) - pn,
                               "SUBSYSTEM==\"pci\", ATTR{vendor}==\"0x1AF4\", "
                               "ATTR{device}==\"0x%04X\", RUN+=\"system/drivers/d%d.wap\"\n",
                               0x1040 + i,
                               i);
        an += (size_t)snprintf(acpi + an,
                               sizeof(acpi) - an,
                               "SUBSYSTEM==\"acpi\", ATTR{hid}==\"TEST%04d\", "
                               "RUN+=\"system/drivers/a%d.wap\"\n",
                               i,
                               i);
    }
    memset(&state, 0, sizeof(state));
    dm_rules_load_pci_match(&state, pci);
    dm_rules_load_acpi_match(&state, acpi);
    uint32_t last_pci = state.pci_match_rule_count - 1u;
    uint32_t last_acpi = state.acpi_match_rule_count - 1u;
    assert(state.pci_match_rule_count == 10u);
    assert(strcmp(state.pci_match_rules[last_pci].spawn_path, "system/drivers/d9.wap") == 0);
    assert(state.acpi_match_rule_count == 10u);
    assert(strcmp(state.acpi_match_rules[last_acpi].spawn_path, "system/drivers/a9.wap") == 0);
}

static void test_rules_past_the_table_are_reported(void) {
    static device_manager_state_t state;
    static char pci[8192];
    size_t pn = 0;
    for (int i = 0; i < PCI_MATCH_RULE_CAP + 2; ++i) {
        pn += (size_t)snprintf(pci + pn,
                               sizeof(pci) - pn,
                               "SUBSYSTEM==\"pci\", ATTR{vendor}==\"0x1AF4\", "
                               "ATTR{device}==\"0x%04X\", RUN+=\"system/drivers/d%d.wap\"\n",
                               i,
                               i);
    }
    /* Lines of other kinds are not counted against the PCI table. */
    pn += (size_t)snprintf(
        pci + pn, sizeof(pci) - pn, "SUBSYSTEM==\"acpi\", ATTR{hid}==\"PL031\", RUN+=\"x.wap\"\n");
    memset(&state, 0, sizeof(state));
    assert(dm_rules_load_pci_match(&state, pci) == 2u);
    assert(state.pci_match_rule_count == PCI_MATCH_RULE_CAP);
}

static void test_pci_match_rule(void) {
    device_manager_state_t state;
    const char* rules =
        "SUBSYSTEM==\"pci\", ATTR{bus}==\"0x00\", ATTR{slot}==\"0x02\", ATTR{function}==\"0x00\", "
        "ATTR{class}==\"0x03\", ATTR{subclass}==\"0x00\", ATTR{prog_if}==\"0x00\", "
        "RUN+=\"system/drivers/fbpci.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_pci_match(&state, rules);
    assert(state.pci_match_rule_count == 1u);
    assert(state.pci_match_rules[0].bus == 0x00u);
    assert(state.pci_match_rules[0].slot == 0x02u);
    assert(state.pci_match_rules[0].function == 0x00u);
    assert(state.pci_match_rules[0].class_code == 0x03u);
    assert(state.pci_match_rules[0].subclass == 0x00u);
    assert(state.pci_match_rules[0].prog_if == 0x00u);
    assert(strcmp(state.pci_match_rules[0].spawn_path, "system/drivers/fbpci.wap") == 0);
}

/* ATTR{io} pins an ACPI rule to one device by its I/O base. The serial driver is
 * bound to COM1 this way: COM2 can be the kernel's own log port, and a second
 * driver instance on it would fight the kernel for the UART. */
static void test_acpi_rule_io_attr_selects_one_uart(void) {
    device_manager_state_t state;
    pci_device_record_t com1;
    pci_device_record_t com2;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x07\", ATTR{subclass}==\"0x00\", "
                        "ATTR{io}==\"0x3F8\", RUN+=\"system/drivers/serial.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 1u);
    assert(state.acpi_match_rules[0].io_base == 0x3F8u);

    memset(&com1, 0, sizeof(com1));
    com1.bus = 0xFFu;
    com1.class_code = 0x07u;
    com1.subclass = 0x00u;
    com1.io_port_base = 0x3F8u;
    com2 = com1;
    com2.io_port_base = 0x2F8u;
    assert(dm_acpi_rule_matches(&state.acpi_match_rules[0], &com1));
    assert(!dm_acpi_rule_matches(&state.acpi_match_rules[0], &com2));
}

/* Without ATTR{io} an ACPI rule matches by class alone, every instance. */
static void test_acpi_rule_without_io_matches_any_instance(void) {
    device_manager_state_t state;
    pci_device_record_t uart;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x07\", ATTR{subclass}==\"0x00\", "
                        "RUN+=\"system/drivers/serial.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 1u);
    memset(&uart, 0, sizeof(uart));
    uart.bus = 0xFFu;
    uart.class_code = 0x07u;
    uart.io_port_base = 0x2F8u;
    assert(dm_acpi_rule_matches(&state.acpi_match_rules[0], &uart));
    uart.class_code = 0x09u;
    assert(!dm_acpi_rule_matches(&state.acpi_match_rules[0], &uart));
    uart.class_code = 0x07u;
    uart.bus = 0x00u; /* a PCI device is never matched by an ACPI rule */
    assert(!dm_acpi_rule_matches(&state.acpi_match_rules[0], &uart));
}

/* ATTR{hid} selects a device by its ACPI identity, so a PL011 rule spawns its
 * driver for the PL011 and not for a 16550 of the same class. A _HID that does
 * not fit rejects the line rather than leaving a rule that matches anything. */
static void test_acpi_rule_hid_attr_selects_the_chip(void) {
    device_manager_state_t state;
    pci_device_record_t pl011;
    pci_device_record_t uart;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{hid}==\"ARMH0011\", "
                        "RUN+=\"system/drivers/pl011.wap\"\n"
                        "SUBSYSTEM==\"acpi\", ATTR{hid}==\"ARMH00110\", "
                        "RUN+=\"system/drivers/any.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 1u);
    assert(strcmp(state.acpi_match_rules[0].hid, "ARMH0011") == 0);

    memset(&pl011, 0, sizeof(pl011));
    pl011.bus = 0xFFu;
    pl011.class_code = 0x07u;
    (void)snprintf(pl011.hid, sizeof(pl011.hid), "%s", "ARMH0011");
    uart = pl011;
    (void)snprintf(uart.hid, sizeof(uart.hid), "%s", "PNP0501");
    assert(dm_acpi_rule_matches(&state.acpi_match_rules[0], &pl011));
    assert(!dm_acpi_rule_matches(&state.acpi_match_rules[0], &uart));
}

/* Regression: 2026-11-23-console-uart-binding -- once the firmware's console
 * choice reached every UART (console=0 for the rest), an SPCR naming COM2 left
 * the console with no driver: the shipped x86_64 rule binds COM1 only, and
 * COM1 was told it is not the console. ATTR{console}=="1" selects the UART
 * the firmware named, so a rule can bind it wherever it is. */
static void test_acpi_rule_console_attr_selects_the_firmware_console(void) {
    device_manager_state_t state;
    pci_device_record_t com1;
    pci_device_record_t com2;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x07\", ATTR{subclass}==\"0x00\", "
                        "ATTR{console}==\"1\", RUN+=\"system/drivers/uart16550.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 1u);
    memset(&com1, 0, sizeof(com1));
    com1.bus = 0xFFu;
    com1.class_code = 0x07u;
    com1.io_port_base = 0x3F8u;
    com1.acpi_flags = WASMOS_ACPI_DEVICE_CONSOLE_KNOWN;
    com2 = com1;
    com2.io_port_base = 0x2F8u;
    com2.acpi_flags = WASMOS_ACPI_DEVICE_CONSOLE_KNOWN | WASMOS_ACPI_DEVICE_CONSOLE;
    assert(dm_acpi_rule_matches(&state.acpi_match_rules[0], &com2));
    assert(!dm_acpi_rule_matches(&state.acpi_match_rules[0], &com1));
}

/* ENV{RESTART} hands the driver to the supervisor under that restart policy;
 * without it the device manager spawns the driver itself. An unknown policy
 * rejects the line rather than spawning the driver unsupervised. */
static void test_acpi_rule_env_restart_names_a_policy(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x08\", ATTR{subclass}==\"0x03\", "
                        "ENV{RESTART}=\"on-failure\", RUN+=\"system/drivers/rtc.wap\"\n"
                        "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x09\", ATTR{subclass}==\"0x00\", "
                        "RUN+=\"system/drivers/keyboard.wap\"\n"
                        "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x09\", ATTR{subclass}==\"0x02\", "
                        "ENV{RESTART}=\"sometimes\", RUN+=\"system/drivers/mouse.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 2u);
    assert(strcmp(state.acpi_match_rules[0].restart, "on-failure") == 0);
    assert(state.acpi_match_rules[1].restart[0] == '\0');
    assert(strcmp(state.acpi_match_rules[1].spawn_path, "system/drivers/keyboard.wap") == 0);
}

/* A RESTART value that cannot be extracted at all -- longer than any policy
 * name, or unquoted -- rejects the line too, not only a well-formed unknown one.
 *
 * Regression: 2026-11-19-env-restart-unextractable-accepted -- the parser
 * matched ENV{RESTART} only through a successful extraction, so a value that
 * overflowed the 12-byte field ("on-failure-typo") or lacked its quotes made
 * the token fall through as unrecognised and the rule loaded with no policy:
 * the driver a rule asked to supervise was spawned unsupervised, silently. */
static void test_acpi_rule_env_restart_unextractable_rejects_the_line(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x08\", ATTR{subclass}==\"0x03\", "
                        "ENV{RESTART}=\"on-failure-typo\", RUN+=\"system/drivers/rtc.wap\"\n"
                        "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x09\", ATTR{subclass}==\"0x02\", "
                        "ENV{RESTART}=always, RUN+=\"system/drivers/mouse.wap\"\n"
                        "SUBSYSTEM==\"acpi\", ATTR{class}==\"0x09\", ATTR{subclass}==\"0x00\", "
                        "RUN+=\"system/drivers/keyboard.wap\"\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state, rules);
    assert(state.acpi_match_rule_count == 1u);
    assert(strcmp(state.acpi_match_rules[0].spawn_path, "system/drivers/keyboard.wap") == 0);
}

/* ENV{FSTYPE} names a filesystem TYPE for fs-manager to mount, in place of the
 * RUN+= module the device manager would spawn itself. The two are alternatives:
 * a mount rule carries no spawn path at all, which is what keeps `which module
 * serves this type` out of a rule and inside fs-manager. */
static void test_always_spawn_rule_carries_env_fstype(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/home/user\", ENV{FSTYPE}=\"tmpfs\"\n";

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    assert(state.always_spawn_rule_count == 1u);
    assert(strcmp(state.always_spawn_rules[0].fstype, "tmpfs") == 0);
    assert(strcmp(state.always_spawn_rules[0].mount, "/home/user") == 0);
    assert(state.always_spawn_rules[0].spawn_path[0] == '\0');
}

/* A rule names exactly one target. Both spellings on one line describe two
 * different actions for one match and neither describes none, so each is refused
 * rather than resolved by precedence -- a rule that silently did one of the two
 * would be a mount nobody owns, or a driver nobody can stop. */
static void test_rule_needs_exactly_one_target(void) {
    device_manager_state_t state;
    const char* both = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/home/user\", "
                       "ENV{FSTYPE}=\"tmpfs\", RUN+=\"system/drivers/fs_tmpfs.wap\"\n";
    const char* neither = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/home/user\"\n";

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, both);
    assert(state.always_spawn_rule_count == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, neither);
    assert(state.always_spawn_rule_count == 0u);
}

/* ENV{RO} on a boot mount rule: "1" marks the mount request read-only, and
 * any value other than "1" or "0" refuses the line. Beside RUN+= it is refused:
 * a boot rule's module need not be a filesystem, and running it writable would
 * ignore what the line asked (docs/architecture/18-filesystem-stack.md,
 * "Read-Only Mounts"). */
static void test_boot_rule_env_ro(void) {
    device_manager_state_t state;

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(
        &state, "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/ro\", ENV{FSTYPE}=\"tmpfs\", ENV{RO}=\"1\"\n");
    assert(state.always_spawn_rule_count == 1u);
    assert(state.always_spawn_rules[0].read_only == 1u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state,
                               "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/rw\", ENV{FSTYPE}=\"tmpfs\"\n");
    assert(state.always_spawn_rule_count == 1u);
    assert(state.always_spawn_rules[0].read_only == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(
        &state, "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/ro\", ENV{FSTYPE}=\"tmpfs\", ENV{RO}=\"on\"\n");
    assert(state.always_spawn_rule_count == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(
        &state, "SUBSYSTEM==\"boot\", ENV{RO}=\"1\", RUN+=\"system/services/net_stack.wap\"\n");
    assert(state.always_spawn_rule_count == 0u);
}

/* ENV{RO} on a pci or acpi rule refuses the line, whatever its value: a device
 * rule spawns a driver for a device, not a mount, so the key cannot mean
 * anything there, and a key silently ignored reads as one obeyed. */
static void test_device_rule_env_ro_refused(void) {
    device_manager_state_t state;

    memset(&state, 0, sizeof(state));
    dm_rules_load_pci_match(&state,
                            "SUBSYSTEM==\"pci\", ATTR{vendor}==\"0x1AF4\", ENV{RO}=\"1\", "
                            "RUN+=\"system/drivers/virtio_blk.wap\"\n");
    assert(state.pci_match_rule_count == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_pci_match(&state,
                            "SUBSYSTEM==\"pci\", ATTR{vendor}==\"0x1AF4\", ENV{RO}=\"0\", "
                            "RUN+=\"system/drivers/virtio_blk.wap\"\n");
    assert(state.pci_match_rule_count == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(&state,
                             "SUBSYSTEM==\"acpi\", ATTR{hid}==\"ARMH0011\", ENV{RO}=\"1\", "
                             "RUN+=\"system/drivers/pl011.wap\"\n");
    assert(state.acpi_match_rule_count == 0u);

    memset(&state, 0, sizeof(state));
    dm_rules_load_acpi_match(
        &state,
        "SUBSYSTEM==\"acpi\", ATTR{hid}==\"ARMH0011\", RUN+=\"system/drivers/pl011.wap\"\n");
    assert(state.acpi_match_rule_count == 1u);
}

/* A type says WHAT to mount and ENV{MOUNT} says WHERE. Without the second there
 * is no mount request that could be sent, so the rule is refused at load instead
 * of firing into a default path nobody asked for. */
static void test_fstype_rule_requires_a_mount(void) {
    device_manager_state_t state;
    const char* rules = "SUBSYSTEM==\"boot\", ENV{FSTYPE}=\"tmpfs\"\n";

    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    assert(state.always_spawn_rule_count == 0u);
}

static void test_legacy_rule_is_rejected(void) {
    device_manager_state_t state;
    const char* rules = "always_spawn spawn_path=system/drivers/ata.wap\n"
                        "pci_match class=03 spawn_path=system/drivers/fbpci.wap\n"
                        "block_fs unit=0 mount=/boot spawn_path=system/drivers/fs_fat.wap\n";
    memset(&state, 0, sizeof(state));
    dm_rules_load_always_spawn(&state, rules);
    dm_rules_load_pci_match(&state, rules);
    dm_rules_load_block_fs(&state, rules);
    assert(state.always_spawn_rule_count == 0u);
    assert(state.pci_match_rule_count == 0u);
    assert(state.block_fs_rule_count == 0u);
}

/* Regression: 2026-11-21-rule-file-silently-truncated -- device-manager read
 * the boot rule file into DEVMGR_RULE_TEXT_CAP bytes and clamped whatever came
 * back, so a file that grew past the buffer lost its tail without a word: a
 * comment added near the top of default.rules dropped the /wfs/nested mount
 * rule at its end, and the half rule the cut left was parsed as if whole. The
 * read reports more than fits, and only whole lines are kept. */
static void test_a_rule_file_past_the_buffer_keeps_only_whole_lines(void) {
    char text[64];
    const char* file = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/a\", ENV{FSTYPE}=\"tmpfs\"\n"
                       "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/b\"\n";
    uint32_t len;
    int truncated = 0;

    /* The read was given cap + 1 bytes of room and filled them: more follows. */
    memcpy(text, file, sizeof(text));
    len =
        dm_rules_text_usable(text, (int32_t)sizeof(text), (uint32_t)sizeof(text) - 1u, &truncated);
    assert(truncated == 1);
    assert(len > 0u && text[len - 1u] == '\n');
    assert(len <= sizeof(text) - 1u);
    assert(text[len] == '\0');
    assert(memcmp(text, file, len) == 0);
}

static void test_a_rule_file_that_fits_is_kept_whole(void) {
    char text[128];
    const char* file = "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/a\", ENV{FSTYPE}=\"tmpfs\"\n"
                       "SUBSYSTEM==\"boot\", ENV{MOUNT}=\"/b\", ENV{FSTYPE}=\"tmpfs\"";
    uint32_t n = (uint32_t)strlen(file);
    int truncated = 1;

    memcpy(text, file, n);
    assert(dm_rules_text_usable(text, (int32_t)n, (uint32_t)sizeof(text) - 1u, &truncated) == n);
    assert(truncated == 0);
    assert(strcmp(text, file) == 0);
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_always_spawn_rule),
        WASMOS_TEST_CASE(test_always_spawn_rule_carries_env_mount),
        WASMOS_TEST_CASE(test_always_spawn_mount_may_be_nested),
        WASMOS_TEST_CASE(test_always_spawn_rule_carries_env_fstype),
        WASMOS_TEST_CASE(test_rule_needs_exactly_one_target),
        WASMOS_TEST_CASE(test_fstype_rule_requires_a_mount),
        WASMOS_TEST_CASE(test_boot_rule_env_ro),
        WASMOS_TEST_CASE(test_device_rule_env_ro_refused),
        WASMOS_TEST_CASE(test_block_fs_rule),
        WASMOS_TEST_CASE(test_pci_match_rule),
        WASMOS_TEST_CASE(test_rule_sets_past_eight_rules_load_whole),
        WASMOS_TEST_CASE(test_rules_past_the_table_are_reported),
        WASMOS_TEST_CASE(test_legacy_rule_is_rejected),
        WASMOS_TEST_CASE(test_a_rule_file_past_the_buffer_keeps_only_whole_lines),
        WASMOS_TEST_CASE(test_a_rule_file_that_fits_is_kept_whole),
        WASMOS_TEST_CASE(test_acpi_rule_io_attr_selects_one_uart),
        WASMOS_TEST_CASE(test_acpi_rule_without_io_matches_any_instance),
        WASMOS_TEST_CASE(test_acpi_rule_hid_attr_selects_the_chip),
        WASMOS_TEST_CASE(test_acpi_rule_console_attr_selects_the_firmware_console),
        WASMOS_TEST_CASE(test_acpi_rule_env_restart_names_a_policy),
        WASMOS_TEST_CASE(test_acpi_rule_env_restart_unextractable_rejects_the_line),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_device_manager_rules: ok\n");
    return 0;
}
