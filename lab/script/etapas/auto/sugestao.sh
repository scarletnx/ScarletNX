#!/bin/bash
# etapas/auto/sugestao.sh: arquivos sugeridos por categoria
sugestao() {
    case $1 in
    ADDRESS_SPACE_RESERVE_FAILED) echo "src/nx/memory/mem.c" ;;
    GUEST_HEAP_INIT_FAILED) echo "src/nx/hle/svc/svc_mem.c src/nx/memory/mem.c" ;;
    HOST_THREAD_LIMIT) echo "src/nx/hle/kernel/thread.c src/nx/runtime/platform/plat_posix.c" ;;
    JIT_NOT_ENABLED) echo "src/nx/runtime/guest_jit.c" ;;
    CODE_MISSED_BY_RECOMPILER) echo "src/common/cpu/recompiler/llvm/jit_service.c" ;;
    GPU_OOM) echo "src/nx/gpu/vk/cmd.c src/nx/gpu/vk/device.c" ;;
    # o footprint que o iOS conta tem a memoria do guest e a do Metal (2026-11-02)
    KILLED_BY_SYSTEM) echo "src/nx/gpu/vk/memory.c src/nx/memory/mem.c" ;;
    GPU_DRIVER_CRASH) echo "src/nx/gpu/vk/pipeline.c" ;;
    HOST_ABORT_OOM_OR_DRIVER) echo "src/nx/gpu/vk/cmd.c" ;;
    # o crash.c so escreve o relatorio do crash, nunca e a causa: em 2026-10-30 o plano 4b do Jamboree foi para ele
    GUEST_CRASH) echo "" ;;
    SERVICE_COMMAND_MISSING) echo "src/nx/hle/kernel/ipc.c" ;;
    # M801 (2026-11-11): a cena branca ou preta vem do renderer. Sem dica, o plano do Pokopia ia para os comandos am/hid
    IMAGE_WRONG) echo "src/nx/gpu/vk/render.c src/nx/gpu/nvn/nvn_draw.c" ;;
    *) echo "" ;;
    esac
}
