# SPDX-License-Identifier: GPL-3.0-only
"""Manual PPPoS bridge, trace decoder and shared wire helpers.

Modules in this package provide standard-library framing and transports, a
PTY bridge for simulator UARTs, and a trace decoder.  They require no ``sudo``
or ``pppd`` and keep side effects confined to paths passed on the command line.
"""
