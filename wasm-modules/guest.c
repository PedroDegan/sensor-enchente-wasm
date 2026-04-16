// guest.c — Módulo WASM
// Responsabilidade: processar dados brutos do sensor.
// portável em qualquer runtime.
// ============================================================

// Debug opcional via host
extern void wasm_log(const char *msg);
extern void log_int(int value);

// ============================================================
// process()
// Entradas:
//   raw_adc   — leitura bruta do ADC (ex: 1400)
//   adc_seco  — valor ADC em solo seco (ex: 2600)
//   adc_molhado — valor ADC em solo molhado (ex: 1100)
//   limiar    — limiar de ativação de irrigação (ex: 1700)
//
// Saída (int empacotado):
//   bits [7:0]  — umidade em % (0–100)
//   bit  [8]    — flag irrigar (0 = solo OK, 1 = solo seco)
//
// Exemplo: retorno 0x0142 → 66% de umidade, irrigar = 1
// ============================================================

int process(int raw_adc, int adc_seco, int adc_molhado, int limiar) {

    // 1. Normalizar o intervalo para evitar divisão por zero
    int range = adc_seco - adc_molhado;
    if (range <= 0) range = 1;

    // 2. Calcular porcentagem de umidade
    //    100% = solo molhado (raw baixo), 0% = solo seco (raw alto)
    int pct = 100 - ((raw_adc - adc_molhado) * 100 / range);
    if (pct > 100) pct = 100;
    if (pct < 0)   pct = 0;

    // 3. Decidir irrigação com base no limiar dinâmico
    //    Solo seco: raw acima do limiar → irrigar
    int irrigar = (raw_adc > limiar) ? 1 : 0;

    // Log de debug (sem efeito no retorno)
    log_int(pct);

    // 4. Empacotar resultado
    //    bits [7:0] = porcentagem, bit [8] = flag irrigar
    return (irrigar << 8) | (pct & 0xFF);
}
