#pragma once
// Nominal V4.3 connector power using Farid's KCT8103L FEM gain model.
// Choose the lowest SX1262 drive reaching the requested output.
#define DEFAULT_DBM 14
static inline int radio_drive(int dbm)
{
    if (dbm < 4 || dbm > 28)
        return -100;
    if (dbm <= 26)
        return dbm - 13;
    return dbm == 27 ? 15 : 17;
}
