"""Files shared by the Stage 8 production image and its console gate."""

def native_init_seed(work, *, recovery_only=False):
    files = {
        "init.autostart": b"enabled\n",
        "init.default": b"# Configure services in /etc/init.conf.\n",
    }
    for name in ("init", "serviced", "session-console"):
        files[name + ".elf"] = (work / (name + "-c.elf")).read_bytes()
    if not recovery_only:
        files["init.console"] = b"enabled\n"
    return files
