# etapas/auto/fecha.sh: fase da etapa_auto (M1253)
    SRC=$src0
    # status 5: o Ctrl+Esc parou a rodada no fim de uma etapa (lib/historico.sh, painel). A maquina volta como no sair
    if [ $status -eq 5 ]; then
        pesado_solta; solta_modelos; limpa_teste 2>/dev/null || :; devolve_runtime
        info "Parado pelo Ctrl+Esc no fim da etapa: os modelos sairam da memoria, e a $(basename "$TESTE") esta limpa."
    fi
    parar_solta
    pausa
