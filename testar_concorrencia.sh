#!/bin/bash
# Script de teste concorrente para o OSSIM (Trabalho 3)
# Uso: ./testar_concorrencia.sh [cenario1] [cenario2] [cenario3]

CEN1=${1:-cenarios/comparacao.csv}
CEN2=${2:-cenarios/basico.csv}
CEN3=${3:-cenarios/comparacao.csv}

echo "=== A iniciar 3 aplicacoes em paralelo ==="
echo "App 1: $CEN1"
echo "App 2: $CEN2"
echo "App 3: $CEN3"

./build/application "$CEN1" &
PID1=$!
./build/application "$CEN2" &
PID2=$!
./build/application "$CEN3" &
PID3=$!

wait $PID1 $PID2 $PID3
echo "=== Todas as aplicacoes terminaram ==="