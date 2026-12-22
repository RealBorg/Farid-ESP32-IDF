#pragma once
#include "board.h"
// Nominal V4.3 connector power using Farid's KCT8103L FEM gain model.
// Choose the lowest SX1262 drive reaching the requested output.
static inline int radio_drive(int dbm)
{
    if (dbm < 4 || dbm > MAX_TX_DBM)
        return -100;
    if (!BOARD_FEM)
        return dbm;
    if (dbm <= 26)
        return dbm - 13;
    return dbm == 27 ? 15 : 17;
}
