"""Stand-in for the hexdump package: pyronic calls it for debug output the harness does not want."""


def hexdump(*args, **kwargs):
    pass
