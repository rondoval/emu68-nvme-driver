# SPDX-License-Identifier: GPL-2.0-only
"""Every address the drive gets (the driver's queue, I/O, admin, Host Memory Buffer and passthrough code under vamos,
against the drive of drive.c): the drive finds the rings, the data and the lists by its own addresses alone, whatever
lies between the bus and the 68k. The section numbers are those of the NVMe Base Specification 2.1."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

PAGE = 4096
LIST = 512                          # PRP entries in a page
FAR = 0x50000000                    # where the place "far" is (dma.c)
CROSSING = 0x1_00000000 - FAR - 0x100000    # 1 MiB into "far" the bus address passes 4 GiB
OFFSETS = [
    pytest.param(0, id="none"),
    pytest.param(0x40000000, id="low"),
    pytest.param(0x10_00000000, id="past-32-bits"),
    pytest.param(CROSSING, id="crossing-4-GiB"),
]
IOERR_BADLENGTH = "-4"


@pytest.fixture(params=OFFSETS)
def steps(request, logic_program):
    """What the drive saw at each of the steps given, as LogicDma prints them; the first starts the controller."""
    program = logic_program("LogicDma")
    offset = request.param

    def run(*given: str) -> list[dict[str, str]]:
        found = program.run(f"start={offset >> 32:#x},{offset & 0xffffffff:#x}", *given).steps()
        assert len(found) == len(given) + 1
        assert found[0]["error"] == "0"
        for step in found:
            assert (step["strays"], step["broken"]) == ("0", "no"), "an address led the drive astray"
            assert step["cache_strays"] == "0", "a cache operation missed the drive's RAM"
        return found[1:]

    return run


def moved(step: dict[str, str]) -> tuple[str, str, int, int]:
    """Where the step's one transfer was, how it ended, its bytes and its list pages."""
    assert (step["error"], step["transfers"], step["data"]) == ("0", "1", "yes")
    return step["place"], step["replied"], int(step["bytes"]), int(step["lists"])


@pytest.mark.parametrize("command", ["read", "write"])
@pytest.mark.parametrize("start,size,lists", [
    pytest.param(0, PAGE, 0, id="one-page"),
    pytest.param(0x200, PAGE, 0, id="two-pages"),
    pytest.param(0, 3 * PAGE, 1, id="small-list"),
    pytest.param(0x840, 32 * PAGE, 1, id="full-small-list"),
    pytest.param(0x840, 33 * PAGE, 1, id="large-list"),
])
def test_the_data_of_a_request(steps, command, start, size, lists):
    (step,) = steps(f"{command}=ram,{start},{size}")
    assert moved(step) == ("buffer", "yes", size, lists)


@pytest.mark.parametrize("start,entries,lists", [
    pytest.param(0, LIST, 1, id="full-list-page"),
    pytest.param(0, LIST + 1, 2, id="two-list-pages"),
    pytest.param(0, 2 * LIST - 1, 2, id="two-full-list-pages"),
    pytest.param(0x840, 2047, 5, id="largest-request"),
])
def test_a_transfer_whose_list_is_chained(steps, start, entries, lists):
    """4.3.1: the last entry of a list page leads to the next one, unless it is the last of the list."""
    size = (entries + 1) * PAGE
    (step,) = steps(f"read=far,{start},{size}")
    assert moved(step) == ("buffer", "yes", size, lists)


@pytest.mark.parametrize("command", ["read", "write"])
@pytest.mark.parametrize("buffer", ["slow,0,4096", "slow,0,65536", "ram,2,4096"])
def test_a_buffer_the_drive_cannot_use_is_copied_through_the_pool(steps, command, buffer):
    size = int(buffer.split(",")[2])
    first, again = steps(f"{command}={buffer}", f"{command}={buffer}")
    assert moved(first)[:3] == moved(again)[:3] == ("pool", "yes", size)
    assert first["held"] == again["held"], "a buffer was not given back"


@pytest.mark.parametrize("ranges", [1, 256])
def test_the_ranges_of_a_trim(steps, ranges):
    before, step = steps("read=ram,0,512", f"trim={ranges}")
    assert moved(step) == ("pool", "yes", 16 * ranges, 0)
    assert step["held"] == before["held"]


@pytest.mark.parametrize("start", [0, 0x800])
def test_an_admin_command_s_page_of_data(steps, start):
    """At 0x800 it lies in two pages: 4.1.1 has the second in PRP2."""
    (step,) = steps(f"identify={start}")
    assert moved(step) == ("buffer", "no", PAGE, 0)


def test_the_time_goes_to_the_drive_from_the_pool(steps):
    """Not from the task's stack, which the drive may not reach."""
    before, step = steps("read=ram,0,512", "timestamp")
    assert moved(step) == ("pool", "no", 8, 0)
    assert step["held"] == before["held"]


def test_the_queues_after_a_reset(steps):
    """The admin queue's registers and both Create commands again, the I/O pair's sent by callbacks."""
    before, reset, after = steps("read=ram,0,4096", "reset", "read=ram,0x200,65536")
    assert reset["error"] == "0"
    assert reset["held"] == before["held"]
    assert moved(after) == ("buffer", "yes", 65536, 1)


@pytest.mark.parametrize("preferred,minimum,chunks", [
    pytest.param(64, 16, 1, id="in-one-piece"),
    pytest.param(1024, 64, 2, id="in-pieces"),
    pytest.param(700, 64, 2, id="in-pieces-from-an-odd-page-count"),
])
def test_the_host_memory_buffer(steps, preferred, minimum, chunks):
    """The descriptor list and each piece, handed back after a reset, and nothing of it left in the end."""
    before, given, reset, freed = steps("read=ram,0,512", f"hostmem={preferred},{minimum}", "reset", "hostmem_free")
    assert (given["hostmem"], given["hostmem_sound"], given["hostmem_returned"]) == ("yes", "yes", "no")
    assert (reset["hostmem"], reset["hostmem_sound"], reset["hostmem_returned"]) == ("yes", "yes", "yes")
    assert given["hostmem_pages"] == reset["hostmem_pages"]
    assert int(given["hostmem_chunks"]) >= chunks
    assert minimum <= int(given["hostmem_pages"]) <= preferred
    assert freed["hostmem"] == "no"
    assert freed["held"] == before["held"]


@pytest.mark.parametrize("buffer,place", [
    ("ram,0,4096", "buffer"),
    ("ram,0x800,4096", "buffer"),
    ("ram,0,8192", "buffer"),
    pytest.param("ram,0x800,8192", "pool", id="three-pages"),
    pytest.param("ram,0,100", "pool", id="part-of-a-cache-line"),
    pytest.param("slow,0x800,8192", "pool", id="out-of-reach"),
])
def test_an_application_s_command(steps, buffer, place):
    """4.1.1: from the third page on PRP2 would be a list, so three pages go through a buffer of two."""
    before, step = steps("read=ram,0,512", f"passthrough={buffer}")
    assert moved(step) == (place, "yes", int(buffer.split(",")[2]), 0)
    assert step["held"] == before["held"]


def test_an_application_s_command_with_more_than_two_pages_is_refused(steps):
    (step,) = steps("passthrough=ram,0,8196")
    assert (step["error"], step["replied"], step["transfers"]) == (IOERR_BADLENGTH, "yes", "0")


def test_an_application_s_command_without_a_buffer_gets_a_page(steps):
    before, step = steps("read=ram,0,512", "passthrough_none")
    assert moved(step) == ("pool", "yes", PAGE, 0)
    assert step["held"] == before["held"]
