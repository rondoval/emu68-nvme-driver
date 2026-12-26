# SPDX-License-Identifier: GPL-2.0-only
"""A controller's start (hw_init() under vamos, over a fake pcie.library): it asks once at which offset
the drive finds the RAM and which of it, and lives with a library that does not know the questions."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

ERR_CONTROLLER_ERROR = "-2"
LOW, HIGH = 0x01000000, 0x40000000      # where a CM4's two blocks of RAM start


@pytest.fixture
def steps(logic_program, tree_blobs):
    """The controller after each of the steps given, as LogicStart prints them."""
    program = logic_program("LogicStart")

    def run(*given: str) -> list[dict[str, str]]:
        tree, *found = program.run("tree=TREES:cm4-guest.dtb", *given,
                                   volumes={"TREES": tree_blobs("cm4-guest")}).steps()
        assert len(found) == len(given)
        return found

    return run


def offset(step: dict[str, str]) -> int:
    return int(step["offset_high"], 16) << 32 | int(step["offset_low"], 16)


def blocks(step: dict[str, str]) -> list[int]:
    """Where the blocks of RAM start that the driver uses for the drive."""
    return [int(step[f"block.{i}"], 16) for i in range(int(step["blocks"]))]


@pytest.mark.parametrize("bus", [0, 0x40000000, 0x10_00000000, 0x12_C0000000])
def test_a_start_asks_for_the_dma_offset_and_the_window_once(steps, bus):
    (step,) = steps(f"start={bus >> 32:#x},{bus & 0xffffffff:#x}")
    assert (step["error"], step["asked"], step["masters"]) == ("0", "2", "1")
    assert step["owned"] == step["mapped"] == step["preset"] == "yes"
    assert (offset(step), blocks(step)) == (bus, [LOW, HIGH])


@pytest.mark.parametrize("window, left", [
    ("0,0x80000000", [LOW, HIGH]),
    ("0x01000000,0x78800000", [LOW, HIGH]),
    ("0,0x40000000", [LOW]),
    ("0x40000000,0x80000000", [HIGH]),
    ("0,0x78000000", [LOW]),
])
def test_ram_the_drive_does_not_reach_is_left_out(steps, window, left):
    """A block has to lie in the window whole: the DMA pool takes memory from anywhere in it."""
    (step,) = steps(f"start_window={window}")
    assert (step["error"], blocks(step), offset(step)) == ("0", left, 0x40000000)


def test_a_drive_that_reaches_no_ram_is_not_started(steps):
    (step,) = steps("start_window=0x80000000,0xffffffff")
    assert (step["error"], step["owned"], step["masters"]) == (ERR_CONTROLLER_ERROR, "no", "0")


def test_the_blocks_are_looked_up_again_at_each_start(steps):
    *_, second = steps("start_window=0,0x40000000", "stop", "start=0,0")
    assert blocks(second) == [LOW, HIGH]


def test_each_start_asks_again(steps):
    first, stopped, second = steps("start=0x10,0", "stop", "start=0,0x40000000")
    assert (offset(first), offset(second)) == (0x10_00000000, 0x40000000)
    assert [step["asked"] for step in (first, stopped, second)] == ["2", "0", "2"]


def test_a_library_that_knows_neither_tag_leaves_all_ram_at_its_own_address(steps):
    """The controller still holds the offset of an earlier start."""
    _, _, old = steps("start=0x10,0", "stop", "start_old")
    assert (old["error"], old["asked"], old["preset"]) == ("0", "2", "yes")
    assert (offset(old), blocks(old)) == (0, [LOW, HIGH])


def test_a_library_that_knows_the_offset_alone_leaves_all_ram(steps):
    (step,) = steps("start_no_window=0x10,0")
    assert (offset(step), blocks(step)) == (0x10_00000000, [LOW, HIGH])


@pytest.mark.parametrize("board", ["start_unmapped", "start_owned", "start_gone"])
def test_a_start_that_fails_leaves_the_board_alone(steps, board):
    (step,) = steps(board)
    assert step["error"] == ERR_CONTROLLER_ERROR
    assert (step["owned"], step["asked"], step["masters"]) == ("no", "0", "0")
