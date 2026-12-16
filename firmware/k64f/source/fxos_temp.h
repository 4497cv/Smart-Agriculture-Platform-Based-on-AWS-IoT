/*
 * fxos_temp.h
 * Lectura de la temperatura del die del FXOS8700CQ de la FRDM-K64F (I2C0).
 *
 * El registro TEMP (0x51) es un entero con signo de 8 bits:
 *   - sensibilidad calibrada de fabrica: 0.96 C por LSB
 *   - offset NO calibrado: ajusta FXOS_TEMP_OFFSET_CENTI si comparas
 *     contra un termometro de referencia.
 * Solo se actualiza con el magnetometro activo (modo hibrido).
 */
#ifndef FXOS_TEMP_H_
#define FXOS_TEMP_H_

#include <stdbool.h>
#include <stdint.h>

/* Offset de calibracion en centesimas de grado (ej. -150 = -1.50 C). */
#ifndef FXOS_TEMP_OFFSET_CENTI
#define FXOS_TEMP_OFFSET_CENTI 0
#endif

/* Configura los pines PTE24/PTE25, I2C0 y el FXOS8700. true si lo encontro. */
bool FXOS_Temp_Init(void);

/* Lee la temperatura en centesimas de grado C. false si falla el I2C. */
bool FXOS_Temp_ReadCenti(int32_t *centiC);

#endif /* FXOS_TEMP_H_ */
