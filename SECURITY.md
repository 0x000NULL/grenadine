# Security

Please report a security problem privately, with the **Report a vulnerability** button on this
repository's **Security** tab, rather than in a public issue.

recomp reads files it cannot trust: PS2 ELF executables, disc images (ISO and, with
`-DRECOMP_DISC=ON`, CHD), pad scripts, and the inventory and trace JSON files of earlier runs. The
binaries it produces read the files a guest program asks for through `host:` and the memory card
folder. A crash, hang or memory error that a crafted input can cause in recomp or in a produced
binary is worth reporting. The code recomp generates from a guest program runs with that program's
behaviour; translating an untrusted program does not make it safe to run.
