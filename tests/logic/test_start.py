# SPDX-License-Identifier: GPL-2.0-only
"""A controller's start (hw_init() under vamos, over a fake pcie.library): it asks for the board's DMA offset once,
and lives with a library that does not know the question."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

ERR_CONTROLLER_ERROR = "-2"


@pytest.fixture
def steps(logic_program):
    """The controller after each of the steps given, as LogicStart prints them."""
    program = logic_program("LogicStart")

    def run(*given: str) -> list[dict[str, str]]:
        found = program.run(*given).steps()
        assert len(found) == len(given)
        return found

    return run


def offset(step: dict[str, str]) -> int:
    return int(step["offset_high"], 16) << 32 | int(step["offset_low"], 16)


@pytest.mark.parametrize("bus", [0, 0x40000000, 0x10_00000000, 0x12_C0000000])
def test_a_start_asks_for_the_dma_offset_once(steps, bus):
    (step,) = steps(f"start={bus >> 32:#x},{bus & 0xffffffff:#x}")
    assert (step["error"], step["asked"], step["masters"]) == ("0", "1", "1")
    assert step["owned"] == step["mapped"] == "yes"
    assert offset(step) == bus


def test_each_start_asks_again(steps):
    first, stopped, second = steps("start=0x10,0", "stop", "start=0,0x40000000")
    assert (offset(first), offset(second)) == (0x10_00000000, 0x40000000)
    assert [step["asked"] for step in (first, stopped, second)] == ["1", "0", "1"]


def test_a_library_that_does_not_know_the_tag_leaves_the_offset_at_zero(steps):
    """The controller still holds the offset of an earlier start."""
    _, _, old = steps("start=0x10,0", "stop", "start_old")
    assert (old["error"], old["asked"], old["preset"]) == ("0", "1", "yes")
    assert offset(old) == 0


@pytest.mark.parametrize("board", ["start_unmapped", "start_owned", "start_gone"])
def test_a_start_that_fails_leaves_the_board_alone(steps, board):
    (step,) = steps(board)
    assert step["error"] == ERR_CONTROLLER_ERROR
    assert (step["owned"], step["asked"], step["masters"]) == ("no", "0", "0")
