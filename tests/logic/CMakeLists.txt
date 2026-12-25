# The logic tier's programs, run under vamos on the host (emu68-common's
# emu68_logic_program()). No debug definitions here: nothing answers at the debug port under
# vamos.
set(NVME_DRIVER_DIR ${PROJECT_SOURCE_DIR}/nvme.device)

# nvme_logic_program(<name> <sources>...): one program, with the driver's include paths and weak
# stand-ins for the driver functions it does not build.
function(nvme_logic_program name)
    emu68_logic_program(${name}
        SOURCES ${ARGN} stubs.c
        INCLUDES ${PROJECT_SOURCE_DIR} ${NVME_DRIVER_DIR}/include ${NVME_DRIVER_DIR}/mounter
        LIBRARIES Emu68PCIe::pcie_headers
        OPTIONS ${NVME_TEST_WARNINGS})
    # config.h wants them; nothing here looks at them
    target_compile_definitions(${name} PRIVATE DEVICE_VERSION=0 DEVICE_REVISION=0 DEVICE_IDSTRING="logic"
        VD_IDSTRING="logic")
endfunction()

# LogicStart: what a controller's start asks of pcie.library.
nvme_logic_program(LogicStart start.c)

# LogicDma: every address the drive gets, followed by a model of the drive.
nvme_logic_program(LogicDma dma.c drive.c execmem.c
    ${NVME_DRIVER_DIR}/src/nvme/nvme_io.c ${NVME_DRIVER_DIR}/src/nvme/nvme_admin.c
    ${NVME_DRIVER_DIR}/src/nvme/nvme_queue.c ${NVME_DRIVER_DIR}/src/nvme/nvme_hmb.c
    ${NVME_DRIVER_DIR}/src/nvme/nvme_completion.c ${NVME_DRIVER_DIR}/src/nvme/nvme_passthru.c
    ${NVME_DRIVER_DIR}/src/nvme/nvme_constants.c)
