#include "defs.h"

// Globals
int PvArray[MAX_DEPTH];
int History[2][64][64];
static int16_t ContHist[12][64][12][64];
static int16_t CapHist[12][64][6];

#define CORRHIST_SIZE 16384
#define CORRHIST_MASK (CORRHIST_SIZE - 1)
#define CORRHIST_GRAIN 256
#define CORRHIST_MAX 16384

static int16_t PawnCorrHist[2][CORRHIST_SIZE];
static int16_t NonPawnCorrHist[2][2][CORRHIST_SIZE];
static int16_t ContCorrHist[2][12][64];

Move KillerMoves[MAX_DEPTH][2];

#define HIST_MAX 16384

typedef struct {
    int staticEval;
    int movedPiece;
    int moveTo;
    Move excludedMove;
    int doubleExt;
    int16_t (*contHist)[64];
} SearchStack;

static SearchStack SearchStackBuf[MAX_DEPTH + 10];
static int NmpMinPly = 0;
static uint64_t RootMoveNodes[64][64];

static void ResetSearchStack(void) {
    NmpMinPly = 0;
    Move noMove = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    for (int i = 0; i < MAX_DEPTH + 10; ++i) {
        SearchStackBuf[i].staticEval = -INF;
        SearchStackBuf[i].movedPiece = EMPTY;
        SearchStackBuf[i].moveTo = NO_SQ;
        SearchStackBuf[i].excludedMove = noMove;
        SearchStackBuf[i].doubleExt = 0;
        SearchStackBuf[i].contHist = NULL;
    }
}

static inline void UpdateHist16(int16_t *entry, int bonus) {
    int clamped = bonus;
    if (clamped > HIST_MAX) clamped = HIST_MAX;
    else if (clamped < -HIST_MAX) clamped = -HIST_MAX;
    *entry = (int16_t)(*entry + clamped - (*entry * abs(clamped)) / HIST_MAX);
}

static inline int GetQuietHist(int side, int piece, int from, int to, const SearchStack *ss) {
    int score = History[side][from][to];
    if (piece >= P && piece <= k) {
        if (ss[-1].contHist) score += ss[-1].contHist[piece][to];
        if (ss[-2].contHist) score += ss[-2].contHist[piece][to];
        if (ss[-4].contHist) score += ss[-4].contHist[piece][to];
    }
    return score;
}

static inline void UpdateQuietHist(int side, int piece, int from, int to, SearchStack *ss, int bonus) {
    int clamped = bonus;
    if (clamped > HIST_MAX) clamped = HIST_MAX;
    else if (clamped < -HIST_MAX) clamped = -HIST_MAX;
    int cur = History[side][from][to];
    History[side][from][to] = cur + clamped - (cur * abs(clamped)) / HIST_MAX;
    if (piece >= P && piece <= k) {
        if (ss[-1].contHist) UpdateHist16(&ss[-1].contHist[piece][to], clamped);
        if (ss[-2].contHist) UpdateHist16(&ss[-2].contHist[piece][to], clamped);
        if (ss[-4].contHist) UpdateHist16(&ss[-4].contHist[piece][to], clamped);
    }
}

static inline int AdjustEvalWithCorrHist(const Board *pos, const SearchStack *ss, int rawEval) {
    int stm = pos->side;
    int corr = 0;
    corr += (int)PawnCorrHist[stm][pos->pawnKey & CORRHIST_MASK] * 120;
    corr += (int)NonPawnCorrHist[stm][WHITE][pos->nonPawnKey[WHITE] & CORRHIST_MASK] * 90;
    corr += (int)NonPawnCorrHist[stm][BLACK][pos->nonPawnKey[BLACK] & CORRHIST_MASK] * 90;
    if (ss && ss[-1].movedPiece != EMPTY && ss[-1].moveTo != NO_SQ) {
        corr += (int)ContCorrHist[stm][ss[-1].movedPiece][ss[-1].moveTo] * 70;
    }
    int adjusted = rawEval + corr / (CORRHIST_GRAIN * 100);
    const int limit = MATE_SCORE - MAX_DEPTH - 1;
    if (adjusted > limit) adjusted = limit;
    else if (adjusted < -limit) adjusted = -limit;
    return adjusted;
}

static inline void UpdateCorrEntry(int16_t *entry, int scaledDiff, int weight) {
    int val = ((int)(*entry) * (1024 - weight) + scaledDiff * weight) / 1024;
    if (val > CORRHIST_MAX) val = CORRHIST_MAX;
    else if (val < -CORRHIST_MAX) val = -CORRHIST_MAX;
    *entry = (int16_t)val;
}

static inline void UpdateCorrHist(const Board *pos, const SearchStack *ss, int depth, int diff) {
    int weight = depth * depth + 2 * depth + 1;
    if (weight > 128) weight = 128;
    int scaledDiff = diff * CORRHIST_GRAIN;
    if (scaledDiff > CORRHIST_MAX) scaledDiff = CORRHIST_MAX;
    else if (scaledDiff < -CORRHIST_MAX) scaledDiff = -CORRHIST_MAX;

    int stm = pos->side;
    UpdateCorrEntry(&PawnCorrHist[stm][pos->pawnKey & CORRHIST_MASK], scaledDiff, weight);
    UpdateCorrEntry(&NonPawnCorrHist[stm][WHITE][pos->nonPawnKey[WHITE] & CORRHIST_MASK], scaledDiff, weight);
    UpdateCorrEntry(&NonPawnCorrHist[stm][BLACK][pos->nonPawnKey[BLACK] & CORRHIST_MASK], scaledDiff, weight);
    if (ss && ss[-1].movedPiece != EMPTY && ss[-1].moveTo != NO_SQ) {
        UpdateCorrEntry(&ContCorrHist[stm][ss[-1].movedPiece][ss[-1].moveTo], scaledDiff, weight);
    }
}
TT TranspositionTable;
_Static_assert(sizeof(TTEntry) == 16, "TTEntry must be 16 bytes");
_Static_assert(sizeof(TTCluster) == 64, "TTCluster must be 64 bytes");
uint8_t TTAge = 0;
uint64_t GameNoiseSeed = 0;
int EvalNoiseAmp = 0;
int MaxQDepth = 0;
static double GamePieceJitterSeed[5] = { 0.0, 0.0, 0.0, 0.0, 0.0 };
static int ActivePieceJitter[5] = { 0, 0, 0, 0, 0 };
static int HasActivePieceJitter = 0;

static const Personality Personalities[PERS_COUNT] = {
    // name         matB keepP keepQ kAtk trop strm oppC kSaf oMob eMob outp rook spc  bPr pStr pass cnt  clamp
    { "Standard",     0,    0,    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,   0,   0,   0,   0,    0 },
    { "Aggressive", -10,   +6,  +35,  14,   4,   9, +18,   0,  +3,  -1,  +8,  +8,  0, +10,   0,   0, +30,  175 },
    { "Defensive",   +6,   -5,  -35,   0,   0,   0, -15,  16,  +1,  -4,   0,   0,  0,   0, +18,   0, -25,  160 },
    { "Positional",  -8,    0,    0,   0,   0,   0,   0,   5,  +3,  -4, +30, +16, +4, +32, +22, +20, +10,  165 },
    { "Endgame",     +4,   -9,  -50,   0,   0,   0,   0,   4,  +1,  -1,  +8, +10,  0, +24, +14, +75, +25,  175 },
    { "Savage",     -22,   +8,  +45,  24,   7,  15, +35,  -4,  +4,   0,   0,  +8,  0,  +8,   0,   0, +50,  260 },
};

int ActivePersonalityId = PERS_STANDARD;
const Personality *ActivePersonality = &Personalities[PERS_STANDARD];
int RootSide = WHITE;
int LastRootSide = -1;
static int RootMyPhase = 0;
static int RootEnemyPhase = 0;
static int RootMyQueen = 0;
static int RootEnemyQueen = 0;
static int RootMyPawns = 0;
static int LastRootMyPhase = -1;
static int LastRootEnemyPhase = -1;
static int LastRootMyQueen = -1;
static int LastRootEnemyQueen = -1;
static int LastRootMyPawns = -1;

static int ComputeSideMinorRookPhase(const Board *pos, int side) {
    int base = (side == WHITE) ? P : p;
    return __builtin_popcountll(pos->pieces[base + N]) +
           __builtin_popcountll(pos->pieces[base + B]) +
           2 * __builtin_popcountll(pos->pieces[base + R]);
}

static int EqualsIgnoreCaseAscii(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

int SetPersonalityByName(const char *name) {
    if (!name || !*name) return 0;
    for (int i = 0; i < PERS_COUNT; ++i) {
        if (EqualsIgnoreCaseAscii(name, Personalities[i].name)) {
            ActivePersonalityId = i;
            ActivePersonality = &Personalities[i];
            return 1;
        }
    }
    return 0;
}

static uint64_t SplitMix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t NextRngU64(uint64_t *state) {
    if (*state == 0) {
        uint64_t r0 = (uint64_t)(unsigned int)rand();
        uint64_t r1 = (uint64_t)(unsigned int)rand();
        uint64_t r2 = (uint64_t)(unsigned int)rand();
        uint64_t r3 = (uint64_t)(unsigned int)rand();
        *state = SplitMix64((uint64_t)GetTimeMs() ^ (r0 << 48) ^ (r1 << 32) ^ (r2 << 16) ^ r3);
        if (*state == 0) *state = 0x9e3779b97f4a7c15ULL;
    }
    *state = SplitMix64(*state);
    return *state;
}

void ReseedGameNoise(void) {
    static uint64_t rngState = 0;
    GameNoiseSeed = NextRngU64(&rngState);
    for (int t = 0; t < 5; ++t) {
        uint64_t h = SplitMix64(GameNoiseSeed ^ (0x9e3779b97f4a7c15ULL * (uint64_t)(t + 1)));
        double u = (double)(h >> 11) * (1.0 / 9007199254740992.0);
        GamePieceJitterSeed[t] = 2.0 * u - 1.0;
    }
}

static int PositionNoise(U64 posKey, uint64_t seed, int amp) {
    if (amp <= 0) return 0;
    uint64_t h = SplitMix64(posKey ^ seed);
    uint64_t span = (uint64_t)(2 * amp + 1);
    return (int)((h >> 32) % span) - amp;
}

typedef struct {
    int elo;
    int maxDepth;
    uint64_t maxNodes;
    int maxQDepth;
    double tempWdl;
    int evalNoise;
    int pieceJitter;
    int maxBookPly;
} EloLevel;

typedef struct {
    int maxDepth;
    uint64_t maxNodes;
    int maxQDepth;
    double tempWdl;
    int evalNoise;
    int pieceJitter;
    int maxBookPly;
} StrengthParams;

static const EloLevel EloTable[] = {
    { 1200,  3,     3200ULL, 2, 0.0345, 20, 10,  0 },
    { 1400,  4,     4800ULL, 3, 0.0285, 14,  7,  0 },
    { 1600,  6,    11500ULL, 6, 0.0172,  3,  1,  4 },
    { 1800,  8,    16500ULL, 0, 0.0146,  0,  0,  6 },
    { 2100, 11,    26000ULL, 0, 0.0110,  0,  0,  9 },
    { 2400, 14,    50000ULL, 0, 0.0070,  0,  0, 14 },
    { 2750, 18,    90000ULL, 0, 0.0000,  0,  0, 20 },
    { 3000, 30,  1800000ULL, 0, 0.0000,  0,  0, -1 },
    { 3100, 64,        0ULL, 0, 0.0000,  0,  0, -1 }
};

static StrengthParams GetStrengthParams(int elo) {
    const int numLevels = (int)(sizeof(EloTable) / sizeof(EloTable[0]));
    if (elo <= EloTable[0].elo) {
        StrengthParams p = {
            EloTable[0].maxDepth, EloTable[0].maxNodes, EloTable[0].maxQDepth,
            EloTable[0].tempWdl, EloTable[0].evalNoise, EloTable[0].pieceJitter,
            EloTable[0].maxBookPly
        };
        return p;
    }
    if (elo >= EloTable[numLevels - 1].elo) {
        StrengthParams p = {
            EloTable[numLevels - 1].maxDepth, EloTable[numLevels - 1].maxNodes,
            EloTable[numLevels - 1].maxQDepth, EloTable[numLevels - 1].tempWdl,
            EloTable[numLevels - 1].evalNoise, EloTable[numLevels - 1].pieceJitter,
            EloTable[numLevels - 1].maxBookPly
        };
        return p;
    }

    for (int i = 0; i < numLevels - 1; ++i) {
        if (elo >= EloTable[i].elo && elo < EloTable[i + 1].elo) {
            const EloLevel *a = &EloTable[i];
            const EloLevel *b = &EloTable[i + 1];
            double t = (double)(elo - a->elo) / (double)(b->elo - a->elo);

            StrengthParams p;
            p.maxDepth = (int)lround(a->maxDepth * (1.0 - t) + b->maxDepth * t);
            p.tempWdl = a->tempWdl * (1.0 - t) + b->tempWdl * t;
            p.evalNoise = (int)lround(a->evalNoise * (1.0 - t) + b->evalNoise * t);
            p.pieceJitter = (int)lround(a->pieceJitter * (1.0 - t) + b->pieceJitter * t);

            // Strength scales roughly linearly with log(nodes)
            if (a->maxNodes == 0 && b->maxNodes == 0) {
                p.maxNodes = 0;
            } else {
                double aNodes = (a->maxNodes > 0) ? (double)a->maxNodes : 4000000.0;
                double bNodes = (b->maxNodes > 0) ? (double)b->maxNodes : 4000000.0;
                p.maxNodes = (uint64_t)llround(exp(log(aNodes) * (1.0 - t) + log(bNodes) * t));
                if (p.maxNodes < 1) p.maxNodes = 1;
            }

            // 0 means unlimited Q-depth (>= 1800); substitute 8 when bracketing a positive anchor
            if ((a->maxQDepth == 0 && b->maxQDepth == 0) || elo >= 1800) {
                p.maxQDepth = 0;
            } else {
                double aQ = (a->maxQDepth > 0) ? (double)a->maxQDepth : 8.0;
                double bQ = (b->maxQDepth > 0) ? (double)b->maxQDepth : 8.0;
                p.maxQDepth = (int)lround(aQ * (1.0 - t) + bQ * t);
                if (p.maxQDepth < 1) p.maxQDepth = 1;
            }

            // -1 means unlimited book ply; substitute 24 when bracketing a finite anchor
            if (a->maxBookPly < 0 && b->maxBookPly < 0) {
                p.maxBookPly = -1;
            } else {
                double aBook = (a->maxBookPly < 0) ? 24.0 : (double)a->maxBookPly;
                double bBook = (b->maxBookPly < 0) ? 24.0 : (double)b->maxBookPly;
                p.maxBookPly = (int)lround(aBook * (1.0 - t) + bBook * t);
                if (p.maxBookPly < 0) p.maxBookPly = 0;
            }

            if (p.maxDepth < 1) p.maxDepth = 1;
            if (p.tempWdl < 0.0) p.tempWdl = 0.0;
            if (p.evalNoise < 0) p.evalNoise = 0;
            if (p.pieceJitter < 0) p.pieceJitter = 0;
            return p;
        }
    }

    StrengthParams fallback = { MAX_DEPTH, 0ULL, 0, 0.0, 0, 0, -1 };
    return fallback;
}

// Eval weights
extern int PieceValuesMG[13];
extern int PieceValuesEG[13];
extern int PstMG[6][64];
extern int PstEG[6][64];

// MVV-LVA Table [attacker][victim]
int MvvLva[6][6];
void InitMvvLva() {
    int pieceVal[6] = { 100, 300, 300, 500, 900, 10000 };
    for(int attacker = P; attacker <= K; ++attacker) {
        for(int victim = P; victim <= K; ++victim) {
            // Victim value * 100 - Attacker value
            MvvLva[attacker][victim] = pieceVal[victim] * 100 - pieceVal[attacker];
        }
    }
}

int LmrTable[MAX_DEPTH][MAX_MOVES];
void InitLMR() {
    for (int d = 0; d < MAX_DEPTH; ++d) {
        for (int m = 0; m < MAX_MOVES; ++m) {
            if (d >= 1 && m >= 1) {
                LmrTable[d][m] = (int)(0.75 + log(d) * log(m) / 2.25);
            } else {
                LmrTable[d][m] = 0;
            }
        }
    }
}

static inline int IsInsufficientMaterial(const Board *pos) {
    if (pos->pieces[P] | pos->pieces[p] | pos->pieces[R] | pos->pieces[r] | pos->pieces[Q] | pos->pieces[q]) {
        return 0;
    }
    U64 minors = pos->pieces[N] | pos->pieces[n] | pos->pieces[B] | pos->pieces[b];
    int minorCount = __builtin_popcountll(minors);
    if (minorCount <= 1) {
        return 1; // K vs K, KN vs K, KB vs K
    }
    if (minorCount == 2 && (pos->pieces[N] | pos->pieces[n]) == 0 &&
        pos->pieces[B] && pos->pieces[b]) {
        // KB vs KB on same square color
        const U64 lightSquares = 0x55AA55AA55AA55AAULL;
        int wLight = (pos->pieces[B] & lightSquares) != 0;
        int bLight = (pos->pieces[b] & lightSquares) != 0;
        if (wLight == bLight) return 1;
    }
    return 0;
}

static inline int ApplyFiftyMoveDamping(int eval, int fiftyMove) {
    int fifty = fiftyMove;
    if (fifty > 100) fifty = 100;
    else if (fifty < 0) fifty = 0;
    return (eval * (200 - fifty)) / 200;
}

static int EvaluateRaw(const Board *pos) {
    if (IsInsufficientMaterial(pos)) {
        return 0;
    }

    if (NNUE_Loaded) {
        int eval = EvaluateNNUE(pos);
        int phase = (pos->phase > 24) ? 24 : (pos->phase < 0 ? 0 : pos->phase);
        eval = (eval * (700 + phase * 14)) / 1024;
        return ApplyFiftyMoveDamping(eval, pos->fiftyMove);
    }

    int mg = pos->eval_mg;
    int eg = pos->eval_eg;

    U64 wp = pos->pieces[P];
    U64 bp = pos->pieces[p];

    // 1. PAIRE DE FOUS (Bonus : 30 MG / 50 EG)
    if (__builtin_popcountll(pos->pieces[B]) >= 2) { mg += 30; eg += 50; }
    if (__builtin_popcountll(pos->pieces[b]) >= 2) { mg -= 30; eg -= 50; }

    // 2. ANALYSE DES PIONS BLANCS
    U64 bb = wp;
    while(bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        int f = sq % 8;
        int r = sq / 8;
        
        U64 adjFiles = 0;
        if(f > 0) adjFiles |= FileMask[f-1];
        if(f < 7) adjFiles |= FileMask[f+1];

        // Pion isolé (Aucun pion blanc sur les colonnes adjacentes)
        if ((wp & adjFiles) == 0) { mg -= 15; eg -= 15; }
        
        // Pion Doublé (Un autre pion de NOTRE couleur devant nous sur la même colonne)
        U64 aheadMask = (r < 7) ? (0xFFFFFFFFFFFFFFFFULL << (8 * (r + 1))) : 0ULL;
        if (wp & FileMask[f] & aheadMask) { mg -= 10; eg -= 20; }

        // Pion Passé (Aucun pion noir devant sur sa colonne ou adjacentes)
        if (((FileMask[f] | adjFiles) & aheadMask & bp) == 0) {
            int pBonusMg[8] = {0, 5, 10, 20, 35, 60, 100, 0};
            int pBonusEg[8] = {0, 10, 25, 45, 70, 100, 150, 0};
            mg += pBonusMg[r];
            eg += pBonusEg[r];
        }
    }

    // 3. ANALYSE DES PIONS NOIRS
    bb = bp;
    while(bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        int f = sq % 8;
        int r = sq / 8;
        
        U64 adjFiles = 0;
        if(f > 0) adjFiles |= FileMask[f-1];
        if(f < 7) adjFiles |= FileMask[f+1];

        // Pion isolé
        if ((bp & adjFiles) == 0) { mg += 15; eg += 15; } // favorable aux blancs
        
        U64 aheadMask = (1ULL << (8 * r)) - 1;
        
        // Pion Doublé Noir (Pions noirs devant sur la même colonne)
        if (bp & FileMask[f] & aheadMask) { mg += 10; eg += 20; }

        // Pion Passé
        if (((FileMask[f] | adjFiles) & aheadMask & wp) == 0) {
            int pBonusMg[8] = {0, 100, 60, 35, 20, 10, 5, 0};
            int pBonusEg[8] = {0, 150, 100, 70, 45, 25, 10, 0};
            mg -= pBonusMg[r];
            eg -= pBonusEg[r];
        }
    }
    
    // 4. TOURS SUR COLONNES OUVERTES / SEMI-OUVERTES
    for(int side = 0; side <= 1; ++side) {
        U64 rooks = pos->pieces[side == WHITE ? R : r];
        U64 myPawns = pos->pieces[side == WHITE ? P : p];
        U64 enemyPawns = pos->pieces[side == WHITE ? p : P];
        int sign = (side == WHITE) ? 1 : -1;
        
        while(rooks) {
            int sq = __builtin_ctzll(rooks);
            rooks &= rooks - 1;
            int f = sq % 8;
            
            // Y a-t-il un de MES pions sur cette colonne ?
            if ((myPawns & FileMask[f]) == 0) {
                // Y a-t-il un pion ENNEMI ?
                if ((enemyPawns & FileMask[f]) == 0) {
                    // Colonne totalement ouverte
                    mg += sign * 15;
                    eg += sign * 15;
                } else {
                    // Colonne semi-ouverte (seulement bloquée par l'adversaire)
                    mg += sign * 10;
                    eg += sign * 10;
                }
            }
        }
    }

    // 5. MOBILITÉ DES PIÈCES MINEURES (Le contrôle du terrain)
    int mobMg = 0, mobEg = 0;
    U64 occ = pos->pawns[BOTH];
    for(int i=0; i<12; ++i) occ |= pos->pieces[i];
    
    for(int side = 0; side <= 1; ++side) {
        int sign = (side == WHITE) ? 1 : -1;
        U64 myPieces = 0;
        for(int i=0; i<6; ++i) myPieces |= pos->pieces[side == WHITE ? i : i+6];
        
        // Cavaliers : +4 points par case contrôlée
        U64 knights = pos->pieces[side == WHITE ? N : n];
        while(knights) {
            int sq = __builtin_ctzll(knights);
            knights &= knights - 1;
            U64 attacks = KnightAttacks[sq] & ~myPieces;
            int count = __builtin_popcountll(attacks);
            mobMg += sign * count * 4; mobEg += sign * count * 4;
        }
        
        // Fous : +3 points par case contrôlée (grâce aux Magic Bitboards !)
        U64 bishops = pos->pieces[side == WHITE ? B : b];
        while(bishops) {
            int sq = __builtin_ctzll(bishops);
            bishops &= bishops - 1;
            U64 attacks = GetBishopAttacks(sq, occ) & ~myPieces;
            int count = __builtin_popcountll(attacks);
            mobMg += sign * count * 3; mobEg += sign * count * 3;
        }
    }
    mg += mobMg;
    eg += mobEg;

    // 6. SÉCURITÉ DU ROI (King Safety)
    for(int side = 0; side <= 1; ++side) {
        int ksq = pos->king_sq[side];
        int k_f = ksq % 8;
        int k_r = ksq / 8;
        int sign = (side == WHITE) ? 1 : -1;
        int penalty = 0;
        
        // Si le roi est bloqué au centre (colonnes d ou e) en milieu de jeu
        if (k_f == 3 || k_f == 4) { 
            penalty += 20;
        }

        // Analyser les 3 colonnes autour du roi
        for (int f = k_f - 1; f <= k_f + 1; ++f) {
            if (f >= 0 && f <= 7) {
                U64 fileMask = FileMask[f];
                U64 myPawns = pos->pieces[side == WHITE ? P : p];
                U64 enemyPawns = pos->pieces[side == WHITE ? p : P];
                
                // Danger : Colonne totalement ouverte près du roi
                if ((fileMask & myPawns) == 0 && (fileMask & enemyPawns) == 0) {
                    penalty += 25; 
                }
                // Danger : Colonne semi-ouverte pointée vers le roi
                else if ((fileMask & myPawns) == 0) {
                    penalty += 15;
                }
                
                // Qualité du bouclier de pions
                U64 myPawnsOnFile = fileMask & myPawns;
                if (myPawnsOnFile) {
                    int p_sq = (side == WHITE) ? __builtin_ctzll(myPawnsOnFile) : 63 - __builtin_clzll(myPawnsOnFile);
                    int p_r = p_sq / 8;
                    int dist = abs(p_r - k_r);
                    
                    if (dist == 2) penalty += 10;
                    else if (dist > 2) penalty += 20;
                } else {
                    penalty += 20;
                }
            }
        }
        mg -= sign * penalty;
    }

    // Calcul de la phase de jeu (Tapered Eval)
    int phase = pos->phase > 24 ? 24 : pos->phase;
    int score = (mg * phase + eg * (24 - phase)) / 24;
    
    // Tempo Bonus : Petit avantage (10 centipions) au trait
    score += (pos->side == WHITE) ? 10 : -10;

    int eval = (pos->side == WHITE) ? score : -score;
    return ApplyFiftyMoveDamping(eval, pos->fiftyMove);
}

static int ComputeMaterial(const Board *pos) {
    static const int matVals[5] = { 100, 320, 330, 510, 950 };
    int matWhite = 0;
    for (int t = 0; t < 5; ++t) {
        int diff = __builtin_popcountll(pos->pieces[t]) - __builtin_popcountll(pos->pieces[t + 6]);
        matWhite += diff * matVals[t];
    }
    return (pos->side == WHITE) ? matWhite : -matWhite;
}

// Nonlinear King Attack + Open Files on King + Castled-Only Shield Bonus
static void ComputeKingFeatures(const Board *pos, int targetSide, U64 occ, int phase,
                                int *outQuadUnits, int *outOpenFiles, int *outCastledShield) {
    int ksq = (int)pos->king_sq[targetSide];
    if (ksq < 0 || ksq >= 64) {
        *outQuadUnits = 0;
        *outOpenFiles = 0;
        *outCastledShield = 0;
        return;
    }

    int kf = ksq % 8;
    int kr = ksq / 8;

    // Extended king zone: king ring + one rank forward toward the attacker
    U64 ring = KingAttacks[ksq];
    U64 zone = ring | ((targetSide == WHITE) ? (ring << 8) : (ring >> 8));

    int attSide = targetSide ^ 1;
    int attBase = (attSide == WHITE) ? P : p;
    int units = 0;
    int attackers = 0;

    U64 bb = pos->pieces[attBase + N];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        if (KnightAttacks[sq] & zone) { units += 2; attackers++; }
    }

    bb = pos->pieces[attBase + B];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        if (GetBishopAttacks(sq, occ) & zone) { units += 2; attackers++; }
    }

    bb = pos->pieces[attBase + R];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        if (GetRookAttacks(sq, occ) & zone) { units += 3; attackers++; }
    }

    bb = pos->pieces[attBase + Q];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        if (GetQueenAttacks(sq, occ) & zone) { units += 5; attackers++; }
    }

    if (units > 22) units = 22;
    // Quadratic scaling when >= 2 pieces coordinate on the king zone
    *outQuadUnits = (attackers >= 2) ? ((units * units) / 12) : (units / 2);

    // Open & semi-open files aimed at king + castled pawn-shield score
    U64 ownPawns = pos->pieces[targetSide == WHITE ? P : p];
    U64 enemyPawns = pos->pieces[attSide == WHITE ? P : p];
    int openF = 0;
    int shield = 0;
    int isCastled = ((targetSide == WHITE && kr <= 1) || (targetSide == BLACK && kr >= 6)) &&
                    (kf <= 2 || kf >= 5);
    int dir = (targetSide == WHITE) ? 1 : -1;
    int r1 = kr + dir;
    int r2 = kr + 2 * dir;

    for (int f = kf - 1; f <= kf + 1; ++f) {
        if (f < 0 || f > 7) continue;
        int noOwn = ((ownPawns & FileMask[f]) == 0);
        int noEnemy = ((enemyPawns & FileMask[f]) == 0);
        if (noOwn && noEnemy) openF += 2;
        else if (noOwn) openF += 1;

        // Reward intact shield only when actually castled on a wing (no penalty for 1.e4 d4)
        if (isCastled) {
            if (r1 >= 0 && r1 <= 7 && (ownPawns & SetMask[r1 * 8 + f])) shield += 2;
            else if (r2 >= 0 && r2 <= 7 && (ownPawns & SetMask[r2 * 8 + f])) shield += 1;
        }
    }
    *outOpenFiles = (openF * phase) / 24;
    *outCastledShield = (shield * phase) / 24;
}

// Enemy-Wing Pawn Storm + King Tropism + Opposite-Side Castling
static int ComputeAttackDrive(const Board *pos, const Personality *pers, int phase) {
    if (phase <= 4) return 0;
    int enemy = RootSide ^ 1;
    int eksq = (int)pos->king_sq[enemy];
    int mksq = (int)pos->king_sq[RootSide];
    if (eksq < 0 || eksq >= 64 || mksq < 0 || mksq >= 64) return 0;

    int ekf = eksq % 8, ekr = eksq / 8;
    int mkf = mksq % 8, mkr = mksq / 8;
    int score = 0;

    // Opposite-side castling bonus / penalty
    int oppCastled = (abs(mkf - ekf) >= 3) &&
                     ((RootSide == WHITE) ? (mkr <= 1 && ekr >= 6) : (mkr >= 6 && ekr <= 1));
    if (oppCastled && pers->oppCastle != 0) {
        score += (pers->oppCastle * phase) / 24;
    }

    // Pawn storm on the 3 files around the enemy king
    if (pers->pawnStorm > 0) {
        static const int stormRank[8] = { 0, 0, 0, 1, 3, 6, 4, 0 };
        U64 stormFiles = FileMask[ekf];
        if (ekf > 0) stormFiles |= FileMask[ekf - 1];
        if (ekf < 7) stormFiles |= FileMask[ekf + 1];

        U64 myPawns = pos->pieces[RootSide == WHITE ? P : p] & stormFiles;
        int stormUnits = 0;
        while (myPawns) {
            int sq = __builtin_ctzll(myPawns);
            myPawns &= myPawns - 1;
            int relR = (RootSide == WHITE) ? (sq / 8) : (7 - (sq / 8));
            stormUnits += stormRank[relR];
        }
        int mult = oppCastled ? 3 : 2;
        score += (stormUnits * pers->pawnStorm * mult * phase) / 48;
    }

    // King tropism: pull N/B/R/Q steadily toward enemy king
    if (pers->kingTropism > 0) {
        static const int tropW[4] = { 2, 1, 2, 3 }; // N, B, R, Q
        int base = (RootSide == WHITE) ? P : p;
        int tropUnits = 0;
        for (int t = 0; t < 4; ++t) {
            U64 bb = pos->pieces[base + 1 + t];
            while (bb) {
                int sq = __builtin_ctzll(bb);
                bb &= bb - 1;
                int dist = abs((sq % 8) - ekf) + abs((sq / 8) - ekr);
                if (dist < 6) tropUnits += (6 - dist) * tropW[t];
            }
        }
        score += (tropUnits * pers->kingTropism * phase) / 48;
    }
    return score;
}

static inline U64 ComputePawnAttacksBB(U64 pawns, int side) {
    if (side == WHITE) {
        return ((pawns & ~FileMask[0]) << 7) | ((pawns & ~FileMask[7]) << 9);
    }
    return ((pawns & ~FileMask[0]) >> 9) | ((pawns & ~FileMask[7]) >> 7);
}

// Centered safe N/B/R mobility (excludes own pieces and enemy pawn attacks)
static int ComputeSafeMobility(const Board *pos, int side, U64 occ) {
    int base = (side == WHITE) ? P : p;
    U64 ownPieces = 0;
    for (int i = 0; i < 6; ++i) ownPieces |= pos->pieces[base + i];
    U64 enPawns = pos->pieces[side == WHITE ? p : P];
    U64 safeMask = ~(ownPieces | ComputePawnAttacksBB(enPawns, side ^ 1));

    int mob = 0;
    U64 bb = pos->pieces[base + N];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        mob += __builtin_popcountll(KnightAttacks[sq] & safeMask) - 4;
    }
    bb = pos->pieces[base + B];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        mob += __builtin_popcountll(GetBishopAttacks(sq, occ) & safeMask) - 5;
    }
    bb = pos->pieces[base + R];
    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;
        mob += __builtin_popcountll(GetRookAttacks(sq, occ) & safeMask) - 5;
    }
    return mob;
}

// Knight Outposts (ranks 4..6, files b..g, pawn-supported, immune to enemy pawns)
static int CountOutposts(const Board *pos, int side) {
    U64 knights = pos->pieces[side == WHITE ? N : n];
    U64 myPawns = pos->pieces[side == WHITE ? P : p];
    U64 enPawns = pos->pieces[side == WHITE ? p : P];
    U64 outpostRanks = (side == WHITE)
        ? (RankMask[3] | RankMask[4] | RankMask[5])
        : (RankMask[4] | RankMask[3] | RankMask[2]);
    knights &= outpostRanks & ~(FileMask[0] | FileMask[7]);

    int count = 0;
    while (knights) {
        int sq = __builtin_ctzll(knights);
        knights &= knights - 1;
        // Must be defended by own pawn
        if (!(PawnAttacks[side ^ 1][sq] & myPawns)) continue;
        // Must not be attackable by any enemy pawn on adjacent files ahead
        int f = sq % 8, r = sq / 8;
        U64 adj = FileMask[f - 1] | FileMask[f + 1];
        U64 ahead = (side == WHITE)
            ? ((r < 7) ? (0xFFFFFFFFFFFFFFFFULL << (8 * (r + 1))) : 0ULL)
            : ((r > 0) ? ((1ULL << (8 * r)) - 1ULL) : 0ULL);
        if ((enPawns & adj & ahead) == 0) count++;
    }
    return count;
}

// Rook activity: open file (+18), semi-open (+9), 7th rank (+22), scaled by rookActivity / 16
static int ComputeRookActivity(const Board *pos, int side) {
    U64 rooks = pos->pieces[side == WHITE ? R : r];
    U64 myPawns = pos->pieces[side == WHITE ? P : p];
    U64 enPawns = pos->pieces[side == WHITE ? p : P];
    int seventhRank = (side == WHITE) ? 6 : 1;
    int enBackRank = (side == WHITE) ? 7 : 0;
    int enKsq = (int)pos->king_sq[side ^ 1];
    int enOnBack = (enKsq >= 0 && enKsq < 64 && (enKsq / 8) == enBackRank);
    int enSeventhPawns = ((enPawns & RankMask[seventhRank]) != 0);

    int score = 0;
    while (rooks) {
        int sq = __builtin_ctzll(rooks);
        rooks &= rooks - 1;
        int f = sq % 8;
        int r = sq / 8;
        if ((myPawns & FileMask[f]) == 0) {
            if ((enPawns & FileMask[f]) == 0) score += 18;
            else score += 9;
        }
        if (r == seventhRank && (enOnBack || enSeventhPawns)) {
            score += 22;
        }
    }
    return score;
}

// Central Space: safe squares on ranks 2..4 behind own central c..f pawns
static int ComputeCentralSpace(const Board *pos, int side) {
    U64 centralFiles = FileMask[2] | FileMask[3] | FileMask[4] | FileMask[5];
    U64 myPawns = pos->pieces[side == WHITE ? P : p];
    U64 enPawns = pos->pieces[side == WHITE ? p : P];
    U64 enPawnAtt = ComputePawnAttacksBB(enPawns, side ^ 1);
    U64 behind;
    U64 spaceMask;
    if (side == WHITE) {
        behind = (myPawns >> 8) | (myPawns >> 16) | (myPawns >> 24);
        spaceMask = centralFiles & (RankMask[1] | RankMask[2] | RankMask[3]);
    } else {
        behind = (myPawns << 8) | (myPawns << 16) | (myPawns << 24);
        spaceMask = centralFiles & (RankMask[4] | RankMask[5] | RankMask[6]);
    }
    return __builtin_popcountll(behind & spaceMask & ~myPawns & ~enPawnAtt);
}

static inline int SoftClamp(int x, int limit) {
    if (limit <= 0) return 0;
    int ax = (x < 0) ? -x : x;
    int knee = limit / 2;
    if (ax <= knee) return x;
    int excess = ax - knee;
    int rem = limit - knee;
    int mag = knee + (int)(((int64_t)rem * excess) / (rem + excess));
    return (x < 0) ? -mag : mag;
}

static int EvaluatePersonalityDelta(const Board *pos, const Personality *pers) {
    int phase = (pos->phase > 24) ? 24 : pos->phase;
    if (phase < 0) phase = 0;

    int tradeRootBonus = 0;
    int rootBonus = 0;
    int whiteBonus = 0;

    // 1. Root-anchored trade preferences (split myPhase vs enemyPhase, separate keepQueens)
    if (pers->keepPieces != 0) {
        if (pers->keepPieces > 0) {
            int myPhase = ComputeSideMinorRookPhase(pos, RootSide);
            tradeRootBonus += pers->keepPieces * (myPhase - RootMyPhase);
        } else {
            int enemyPhase = ComputeSideMinorRookPhase(pos, RootSide ^ 1);
            tradeRootBonus += pers->keepPieces * (enemyPhase - RootEnemyPhase);
        }
    }
    if (pers->keepQueens != 0) {
        if (pers->keepQueens > 0) {
            int myQueen = __builtin_popcountll(pos->pieces[RootSide == WHITE ? Q : q]);
            tradeRootBonus += pers->keepQueens * (myQueen - RootMyQueen);
        } else {
            int enemyQueen = __builtin_popcountll(pos->pieces[RootSide == WHITE ? q : Q]);
            tradeRootBonus += pers->keepQueens * (enemyQueen - RootEnemyQueen);
        }
    }
    // Keep pawns while trading pieces for Endgame (avoids sterile drawn pawnless endings)
    if (pers->passedPawn >= 50 && pers->keepPieces < 0) {
        int matSide = ComputeMaterial(pos);
        int rootMat = (pos->side == RootSide) ? matSide : -matSide;
        if (rootMat >= -50) {
            int myPawns = __builtin_popcountll(pos->pieces[RootSide == WHITE ? P : p]);
            tradeRootBonus += (myPawns - RootMyPawns) * 6;
        }
    }

    U64 occ = 0;
    if (pers->kingAttack != 0 || pers->kingSafety != 0 ||
        pers->ownMobility != 0 || pers->oppMobility != 0) {
        for (int i = 0; i < 12; ++i) occ |= pos->pieces[i];
    }

    // 2. Asymmetric Quadratic King Attack vs. King Safety
    if (pers->kingAttack != 0 || pers->kingSafety != 0) {
        int enemySide = RootSide ^ 1;
        int enemyQuad = 0, enemyOpen = 0, enemyShield = 0;
        int ownQuad = 0, ownOpen = 0, ownShield = 0;

        if (pers->kingAttack != 0 || pers->kingSafety > 0) {
            ComputeKingFeatures(pos, enemySide, occ, phase,
                                &enemyQuad, &enemyOpen, &enemyShield);
        }
        if (pers->kingSafety != 0) {
            ComputeKingFeatures(pos, RootSide, occ, phase,
                                &ownQuad, &ownOpen, &ownShield);
        }

        if (pers->kingAttack != 0) {
            rootBonus += pers->kingAttack * (enemyQuad + enemyOpen);
        }
        if (pers->kingSafety > 0) {
            rootBonus -= pers->kingSafety * (ownQuad + ownOpen);
            rootBonus += (pers->kingSafety * (ownShield - enemyShield)) / 2;
        } else if (pers->kingSafety < 0) {
            // Reduced sensitivity to enemy attackers without rewarding own shield damage
            rootBonus -= pers->kingSafety * ownQuad;
        }
    }

    // 2b. Directional Attack Drive (Opposite-side castling, Pawn storm, King tropism)
    if (pers->oppCastle != 0 || pers->pawnStorm > 0 || pers->kingTropism > 0) {
        rootBonus += ComputeAttackDrive(pos, pers, phase);
    }

    // 2c. Safe Mobility Squeeze (own piece activity & opponent restriction)
    if (pers->ownMobility != 0) {
        rootBonus += pers->ownMobility * ComputeSafeMobility(pos, RootSide, occ);
    }
    if (pers->oppMobility != 0) {
        rootBonus += pers->oppMobility * ComputeSafeMobility(pos, RootSide ^ 1, occ);
    }

    // 2d. Knight Outposts (symmetric)
    if (pers->outpost != 0) {
        whiteBonus += (CountOutposts(pos, WHITE) - CountOutposts(pos, BLACK)) * pers->outpost;
    }

    // 2e. Rook Activity: open/semi-open files & 7th rank (symmetric)
    if (pers->rookActivity != 0) {
        int rookDiff = ComputeRookActivity(pos, WHITE) - ComputeRookActivity(pos, BLACK);
        whiteBonus += (rookDiff * pers->rookActivity) / 16;
    }

    // 2f. Central Space (symmetric, phase-scaled)
    if (pers->space != 0 && phase > 4) {
        int spaceDiff = ComputeCentralSpace(pos, WHITE) - ComputeCentralSpace(pos, BLACK);
        whiteBonus += (spaceDiff * pers->space * phase) / 24;
    }

    // 3. Bishop pair (symmetric)
    if (pers->bishopPair != 0) {
        int wBP = (__builtin_popcountll(pos->pieces[B]) >= 2) ? 1 : 0;
        int bBP = (__builtin_popcountll(pos->pieces[b]) >= 2) ? 1 : 0;
        whiteBonus += (wBP - bBP) * pers->bishopPair;
    }

    // 4. Pawn structure: doubled & isolated pawns (symmetric, only when pawnStruct > 0)
    if (pers->pawnStruct > 0) {
        U64 wp = pos->pieces[P];
        U64 bp = pos->pieces[p];
        int wWeak = 0, bWeak = 0;
        for (int file = 0; file < 8; ++file) {
            U64 adj = 0;
            if (file > 0) adj |= FileMask[file - 1];
            if (file < 7) adj |= FileMask[file + 1];

            U64 wf = wp & FileMask[file];
            if (wf) {
                int cnt = __builtin_popcountll(wf);
                if (cnt > 1) wWeak += (cnt - 1);
                if ((wp & adj) == 0) wWeak += cnt;
            }

            U64 bf = bp & FileMask[file];
            if (bf) {
                int cnt = __builtin_popcountll(bf);
                if (cnt > 1) bWeak += (cnt - 1);
                if ((bp & adj) == 0) bWeak += cnt;
            }
        }
        whiteBonus += (bWeak - wWeak) * pers->pawnStruct;

        // Connected / protected pawn chains (symmetric)
        U64 wPhalanx = ((wp & ~FileMask[0]) >> 1) | ((wp & ~FileMask[7]) << 1);
        U64 wDefended = ComputePawnAttacksBB(wp, WHITE);
        int wConn = __builtin_popcountll(wp & (wPhalanx | wDefended));

        U64 bPhalanx = ((bp & ~FileMask[0]) >> 1) | ((bp & ~FileMask[7]) << 1);
        U64 bDefended = ComputePawnAttacksBB(bp, BLACK);
        int bConn = __builtin_popcountll(bp & (bPhalanx | bDefended));

        whiteBonus += (wConn - bConn) * (pers->pawnStruct / 2);
    }

    // 5. Endgame passed pawns, protected passers, rook behind passer, king proximity & centralization
    if (pers->passedPawn != 0 && phase < 24) {
        static const int passRankBonus[8] = { 0, 15, 30, 55, 95, 150, 220, 0 };
        U64 wp = pos->pieces[P];
        U64 bp = pos->pieces[p];
        int wksq = (int)pos->king_sq[WHITE];
        int bksq = (int)pos->king_sq[BLACK];
        int kingsValid = (wksq >= 0 && wksq < 64 && bksq >= 0 && bksq < 64);
        int egRawWhite = 0;

        U64 bb = wp;
        while (bb) {
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;
            int file = sq % 8;
            int rank = sq / 8;
            U64 mask = FileMask[file];
            if (file > 0) mask |= FileMask[file - 1];
            if (file < 7) mask |= FileMask[file + 1];
            U64 ahead = (rank < 7) ? (0xFFFFFFFFFFFFFFFFULL << (8 * (rank + 1))) : 0ULL;
            if ((mask & ahead & bp) == 0) {
                int bonus = passRankBonus[rank];
                // Protected passer (+25%)
                if (PawnAttacks[BLACK][sq] & wp) {
                    bonus += bonus / 4;
                }
                // Rook behind passed pawn
                if (rank > 0) {
                    U64 behindFile = FileMask[file] & ((1ULL << (8 * rank)) - 1ULL);
                    if (behindFile & pos->pieces[R]) {
                        bonus += 35;
                    }
                }
                // King proximity to advance square
                if (kingsValid && rank >= 3 && rank < 7) {
                    int targetSq = sq + 8;
                    int tf = targetSq % 8, tr = targetSq / 8;
                    int wDist = abs((wksq % 8) - tf) + abs((wksq / 8) - tr);
                    int bDist = abs((bksq % 8) - tf) + abs((bksq / 8) - tr);
                    bonus += (bDist - wDist) * (rank - 2) * 4;
                }
                egRawWhite += bonus;
            }
        }

        bb = bp;
        while (bb) {
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;
            int file = sq % 8;
            int rank = sq / 8;
            U64 mask = FileMask[file];
            if (file > 0) mask |= FileMask[file - 1];
            if (file < 7) mask |= FileMask[file + 1];
            U64 ahead = (rank > 0) ? ((1ULL << (8 * rank)) - 1ULL) : 0ULL;
            if ((mask & ahead & wp) == 0) {
                int relRank = 7 - rank;
                int bonus = passRankBonus[relRank];
                // Protected passer (+25%)
                if (PawnAttacks[WHITE][sq] & bp) {
                    bonus += bonus / 4;
                }
                // Rook behind passed pawn
                if (rank < 7) {
                    U64 behindFile = FileMask[file] & (0xFFFFFFFFFFFFFFFFULL << (8 * (rank + 1)));
                    if (behindFile & pos->pieces[r]) {
                        bonus += 35;
                    }
                }
                // King proximity to advance square
                if (kingsValid && relRank >= 3 && rank > 0) {
                    int targetSq = sq - 8;
                    int tf = targetSq % 8, tr = targetSq / 8;
                    int bDist = abs((bksq % 8) - tf) + abs((bksq / 8) - tr);
                    int wDist = abs((wksq % 8) - tf) + abs((wksq / 8) - tr);
                    bonus += (wDist - bDist) * (relRank - 2) * 4;
                }
                egRawWhite -= bonus;
            }
        }

        // King centralization in endgame
        if (kingsValid) {
            int wCenterDist = abs(2 * (wksq % 8) - 7) + abs(2 * (wksq / 8) - 7);
            int bCenterDist = abs(2 * (bksq % 8) - 7) + abs(2 * (bksq / 8) - 7);
            egRawWhite += (bCenterDist - wCenterDist) * 5;
        }

        whiteBonus += (egRawWhite * pers->passedPawn * (24 - phase)) / 2400;
    }

    int rootSign = (pos->side == RootSide) ? 1 : -1;
    int sideSign = (pos->side == WHITE) ? 1 : -1;
    int tradeDelta = SoftClamp(rootSign * tradeRootBonus, 90);
    int styleDelta = SoftClamp(rootSign * rootBonus + sideSign * whiteBonus, pers->styleClamp);
    return tradeDelta + styleDelta;
}

static int ApplyPersonalityEval(const Board *pos, int rawEval) {
    if (ActivePersonalityId == PERS_STANDARD) {
        return rawEval;
    }
    const Personality *pers = ActivePersonality;
    int phase = (pos->phase > 24) ? 24 : pos->phase;
    if (phase < 0) phase = 0;

    int eval = rawEval;
    if (pers->matBias != 0 && phase > 0) {
        int mat = ComputeMaterial(pos);
        eval += (mat * pers->matBias * phase) / 2400;
    }
    eval += EvaluatePersonalityDelta(pos, pers);
    return eval;
}

int Evaluate(const Board *pos) {
    int eval = EvaluateRaw(pos);
    if (ActivePersonalityId != PERS_STANDARD) {
        eval = ApplyPersonalityEval(pos, eval);
    }
    if (HasActivePieceJitter) {
        int jitter = 0;
        for (int t = 0; t < 5; ++t) {
            if (ActivePieceJitter[t] != 0) {
                int diff = __builtin_popcountll(pos->pieces[t]) - __builtin_popcountll(pos->pieces[t + 6]);
                jitter += ActivePieceJitter[t] * diff;
            }
        }
        eval += (pos->side == WHITE) ? jitter : -jitter;
    }
    if (EvalNoiseAmp > 0) {
        eval += PositionNoise(pos->posKey, GameNoiseSeed, EvalNoiseAmp);
    }
    return eval;
}

// TT
void InitTT(int mb) {
    // Free existing memory if the GUI changes the hash size during runtime
    if (TranspositionTable.clusters != NULL) {
        free(TranspositionTable.clusters);
        TranspositionTable.clusters = NULL;
    }
    
    int size = (mb * 1024 * 1024) / sizeof(TTCluster);
    if (size < 1) size = 1;
    TranspositionTable.clusters = (TTCluster*)malloc(size * sizeof(TTCluster));
    TranspositionTable.numClusters = size;
    ClearTT();
}

void ClearTT() {
    TTAge = 0;
    LastRootSide = -1;
    LastRootMyPhase = -1;
    LastRootEnemyPhase = -1;
    LastRootMyQueen = -1;
    LastRootEnemyQueen = -1;
    LastRootMyPawns = -1;
    memset(ContHist, 0, sizeof(ContHist));
    memset(CapHist, 0, sizeof(CapHist));
    memset(PawnCorrHist, 0, sizeof(PawnCorrHist));
    memset(NonPawnCorrHist, 0, sizeof(NonPawnCorrHist));
    memset(ContCorrHist, 0, sizeof(ContCorrHist));
    if (!TranspositionTable.clusters) return;
    for(int i = 0; i < TranspositionTable.numClusters; ++i) {
        for(int j = 0; j < TT_CLUSTER_SIZE; ++j) {
            TranspositionTable.clusters[i].entries[j].key = 0;
            TranspositionTable.clusters[i].entries[j].depth = 0;
            TranspositionTable.clusters[i].entries[j].flag = 0;
            TranspositionTable.clusters[i].entries[j].score = 0;
            TranspositionTable.clusters[i].entries[j].eval = TT_EVAL_NONE;
            TranspositionTable.clusters[i].entries[j].age = 0;
            TranspositionTable.clusters[i].entries[j].move_from = NO_SQ;
            TranspositionTable.clusters[i].entries[j].move_to = NO_SQ;
            TranspositionTable.clusters[i].entries[j].move_prom = EMPTY;
            TranspositionTable.clusters[i].entries[j].pad[0] = 0;
            TranspositionTable.clusters[i].entries[j].pad[1] = 0;
        }
    }
}

static inline uint32_t TTKey32(U64 key) {
    uint32_t k = (uint32_t)key;
    return k ? k : 1U;
}

static inline uint32_t TTIndex(U64 key) {
#if defined(__SIZEOF_INT128__)
    return (uint32_t)(((unsigned __int128)key * (uint64_t)TranspositionTable.numClusters) >> 64);
#else
    return (uint32_t)(key % (U64)TranspositionTable.numClusters);
#endif
}

static inline void PrefetchTT(U64 key) {
#if defined(__GNUC__) || defined(__clang__)
    if (TranspositionTable.clusters) {
        __builtin_prefetch(&TranspositionTable.clusters[TTIndex(key)]);
    }
#else
    (void)key;
#endif
}

void StoreTT(U64 key, int depth, int score, int staticEval, int flag, Move move, int ply) {
    if (!TranspositionTable.clusters) return;
    uint32_t index = TTIndex(key);
    uint32_t key32 = TTKey32(key);
    TTCluster *cluster = &TranspositionTable.clusters[index];
    
    if (score > MATE_SCORE - MAX_DEPTH) score += ply;
    else if (score < -MATE_SCORE + MAX_DEPTH) score -= ply;
    
    TTEntry *target = NULL;
    
    // 1. Check if entry already exists with same key in this cluster
    for (int i = 0; i < TT_CLUSTER_SIZE; ++i) {
        if (cluster->entries[i].key == key32) {
            target = &cluster->entries[i];
            break;
        }
    }
    
    if (target) {
        // If entry exists and is from the same search with greater depth, don't overwrite with shallower
        if (target->age == TTAge && target->depth > depth && (flag != 0 || depth == 0)) {
            if (move.from != NO_SQ && target->move_from == NO_SQ) {
                target->move_from = move.from;
                target->move_to = move.to;
                target->move_prom = move.promoted;
            }
            if (target->eval == TT_EVAL_NONE && staticEval != TT_EVAL_NONE) {
                const int nonMateBound = 30000 - MAX_DEPTH - 1;
                int ev = staticEval;
                if (ev > nonMateBound) ev = nonMateBound;
                else if (ev < -nonMateBound) ev = -nonMateBound;
                target->eval = (int16_t)ev;
            }
            return;
        }
    } else {
        // 2. Look for an empty slot
        for (int i = 0; i < TT_CLUSTER_SIZE; ++i) {
            if (cluster->entries[i].key == 0) {
                target = &cluster->entries[i];
                break;
            }
        }
        
        // 3. Replacement policy: select slot with lowest replacement priority
        if (!target) {
            int worstPriority = 1000000;
            for (int i = 0; i < TT_CLUSTER_SIZE; ++i) {
                int ageDiff = (int)(uint8_t)(TTAge - cluster->entries[i].age);
                int priority = (int)cluster->entries[i].depth - (ageDiff * 4);
                if (priority < worstPriority) {
                    worstPriority = priority;
                    target = &cluster->entries[i];
                }
            }
        }
    }
    
    int sameKey = (target->key == key32);
    target->key = key32;
    target->depth = depth;
    target->flag = flag;
    target->age = TTAge;
    
    int tt_score = score;
    const int nonMateBound = 30000 - MAX_DEPTH - 1;
    if (score > MATE_SCORE - MAX_DEPTH) tt_score = 30000 + (score - MATE_SCORE);
    else if (score < -MATE_SCORE + MAX_DEPTH) tt_score = -30000 + (score - (-MATE_SCORE));
    else if (score > nonMateBound) tt_score = nonMateBound;
    else if (score < -nonMateBound) tt_score = -nonMateBound;
    target->score = (int16_t)tt_score;

    if (staticEval != TT_EVAL_NONE) {
        int ev = staticEval;
        if (ev > nonMateBound) ev = nonMateBound;
        else if (ev < -nonMateBound) ev = -nonMateBound;
        target->eval = (int16_t)ev;
    } else if (!sameKey) {
        target->eval = TT_EVAL_NONE;
    }
    
    if (move.from != NO_SQ && !(flag == 1 && target->move_from != NO_SQ)) {
        target->move_from = move.from;
        target->move_to = move.to;
        target->move_prom = move.promoted;
    } else if (!sameKey) {
        target->move_from = NO_SQ;
        target->move_to = NO_SQ;
        target->move_prom = EMPTY;
    }
}

TTEntry* ProbeTT(U64 key) {
    if (!TranspositionTable.clusters) return NULL;
    uint32_t index = TTIndex(key);
    uint32_t key32 = TTKey32(key);
    TTCluster *cluster = &TranspositionTable.clusters[index];
    for(int i = 0; i < TT_CLUSTER_SIZE; ++i) {
        if(cluster->entries[i].key == key32) {
            return &cluster->entries[i];
        }
    }
    return NULL;
}

// Search
long long GetTimeMs() {
    #ifdef _WIN32
    return (long long)GetTickCount();
    #else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return ((long long)tv.tv_sec * 1000) + (tv.tv_usec / 1000);
    #endif
}

long long StartTime;
long long StopTime;
int StopSearch;
uint64_t Nodes;
uint64_t MaxNodes = 0;
int CurrentSearchDepth = 0;

void CheckTime() {
    if (MaxNodes > 0 && CurrentSearchDepth > 1 && Nodes >= MaxNodes) {
        StopSearch = 1;
    }
    // Vérifie le temps plus souvent (tous les 1024 noeuds au lieu de 2048)
    if((Nodes & 1023) == 0) {
        if(GetTimeMs() >= StopTime) StopSearch = 1;
    }
}

static const int see_values[13] = {
    100, 300, 300, 500, 900, 20000, // P, N, B, R, Q, K
    100, 300, 300, 500, 900, 20000, // p, n, b, r, q, k
    0                               // EMPTY
};

int SEE(const Board *pos, Move move, int threshold) {
    int from = move.from;
    int to = move.to;

    int moving_piece = pos->board[from];
    if (moving_piece == EMPTY) {
        moving_piece = GetPieceAt(pos, from, pos->side);
    }
    int attacker_value = see_values[moving_piece];

    int gain = 0;
    int is_ep = (move.move_type == 1);
    if (is_ep) {
        gain = 100; // Pawn
    } else {
        int captured = move.capture;
        if (captured == EMPTY) captured = pos->board[to];
        gain = see_values[captured];
    }

    if (move.promoted != EMPTY) {
        gain += see_values[move.promoted] - 100;
        attacker_value = see_values[move.promoted];
    }

    // Early exits
    if (gain - threshold < 0) return 0;
    if (gain - attacker_value >= threshold) return 1;

    // Build initial occupancy
    U64 occ = 0;
    for (int i = 0; i < 12; ++i) occ |= pos->pieces[i];

    // Remove from square
    occ ^= (1ULL << from);
    if (is_ep) {
        int capSq = (pos->side == WHITE) ? to - 8 : to + 8;
        occ ^= (1ULL << capSq);
    }

    int captured_val[32];
    int num_captures = 0;
    captured_val[num_captures++] = gain;
    int piece_on_to_val = attacker_value;

    int side = pos->side ^ 1;

    while (num_captures < 32) {
        int att_val = 0;
        int att_sq = NO_SQ;

        // 1. Pawn
        U64 pawns = (side == WHITE) ? (PawnAttacks[BLACK][to] & pos->pieces[P] & occ)
                                    : (PawnAttacks[WHITE][to] & pos->pieces[p] & occ);
        if (pawns) {
            att_val = 100;
            att_sq = __builtin_ctzll(pawns);
        } else {
            // 2. Knight
            U64 knights = KnightAttacks[to] & pos->pieces[side == WHITE ? N : n] & occ;
            if (knights) {
                att_val = 300;
                att_sq = __builtin_ctzll(knights);
            } else {
                // 3. Bishop
                U64 bishops = GetBishopAttacks(to, occ) & pos->pieces[side == WHITE ? B : b] & occ;
                if (bishops) {
                    att_val = 300;
                    att_sq = __builtin_ctzll(bishops);
                } else {
                    // 4. Rook
                    U64 rooks = GetRookAttacks(to, occ) & pos->pieces[side == WHITE ? R : r] & occ;
                    if (rooks) {
                        att_val = 500;
                        att_sq = __builtin_ctzll(rooks);
                    } else {
                        // 5. Queen
                        U64 queens = (GetBishopAttacks(to, occ) | GetRookAttacks(to, occ)) & pos->pieces[side == WHITE ? Q : q] & occ;
                        if (queens) {
                            att_val = 900;
                            att_sq = __builtin_ctzll(queens);
                        } else {
                            // 6. King
                            U64 king = KingAttacks[to] & pos->pieces[side == WHITE ? K : k] & occ;
                            if (king) {
                                int enemy = side ^ 1;
                                U64 enemy_pawns = (enemy == WHITE) ? (PawnAttacks[BLACK][to] & pos->pieces[P] & occ)
                                                                   : (PawnAttacks[WHITE][to] & pos->pieces[p] & occ);
                                U64 enemy_knights = KnightAttacks[to] & pos->pieces[enemy == WHITE ? N : n] & occ;
                                U64 enemy_bishops_queens = GetBishopAttacks(to, occ) & (pos->pieces[enemy == WHITE ? B : b] | pos->pieces[enemy == WHITE ? Q : q]) & occ;
                                U64 enemy_rooks_queens = GetRookAttacks(to, occ) & (pos->pieces[enemy == WHITE ? R : r] | pos->pieces[enemy == WHITE ? Q : q]) & occ;
                                U64 enemy_king = KingAttacks[to] & pos->pieces[enemy == WHITE ? K : k] & occ;

                                if (!enemy_pawns && !enemy_knights && !enemy_bishops_queens && !enemy_rooks_queens && !enemy_king) {
                                    att_val = 20000;
                                    att_sq = __builtin_ctzll(king);
                                }
                            }
                        }
                    }
                }
            }
        }

        if (att_sq == NO_SQ) break;

        captured_val[num_captures++] = piece_on_to_val;
        piece_on_to_val = att_val;
        occ ^= (1ULL << att_sq);
        side ^= 1;
    }

    int r[33];
    r[num_captures] = 0;
    for (int k = num_captures - 1; k >= 1; k--) {
        int score = captured_val[k] - r[k + 1];
        r[k] = (score > 0) ? score : 0;
    }
    r[0] = captured_val[0] - r[1];
    return (r[0] >= threshold);
}

static int HasLegalMove(Board *pos) {
    Move moves[MAX_MOVES];
    int count = 0;
    GenerateMoves(pos, moves, &count);
    for (int i = 0; i < count; ++i) {
        if (MakeMove(pos, moves[i])) {
            TakeMove(pos, moves[i]);
            return 1;
        }
    }
    return 0;
}

static int DrawScore(const Board *pos) {
    if (ActivePersonalityId == PERS_STANDARD || ActivePersonality->contempt == 0) {
        return 0;
    }
    int phase = (pos->phase > 24) ? 24 : pos->phase;
    if (phase < 0) phase = 0;
    int drawScore = (ActivePersonality->contempt * phase) / 24;
    return (pos->side == RootSide) ? -drawScore : drawScore;
}

int Quiescence(Board *pos, int alpha, int beta, int qply) {
    Nodes++;
    CheckTime();
    if(StopSearch) return 0;

    if (pos->ply >= MAX_DEPTH - 1 || pos->hisPly >= 1023 || (MaxQDepth > 0 && qply >= MaxQDepth)) {
        return Evaluate(pos);
    }

    int isPvNode = (beta - alpha > 1);
    
    // TT Probe
    TTEntry* tte = ProbeTT(pos->posKey);
    Move bestMoveTT = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    int ttHit = 0;
    int ttScore = 0;
    int ttFlag = 0;
    int ttEval = TT_EVAL_NONE;
    if (tte) {
        ttHit = 1;
        ttFlag = tte->flag;
        ttEval = tte->eval;
        int tt_score = tte->score;
        if (tt_score > 30000 - MAX_DEPTH) {
            tt_score = MATE_SCORE + (tt_score - 30000) - pos->ply;
        } else if (tt_score < -30000 + MAX_DEPTH) {
            tt_score = -MATE_SCORE + (tt_score - (-30000)) + pos->ply;
        } else if (tt_score > MATE_SCORE - MAX_DEPTH) {
            tt_score -= pos->ply;
        } else if (tt_score < -MATE_SCORE + MAX_DEPTH) {
            tt_score += pos->ply;
        }
        ttScore = tt_score;

        if (!isPvNode) {
            if (ttFlag == 0) return ttScore;
            if (ttFlag == 1 && ttScore <= alpha) return ttScore;
            if (ttFlag == 2 && ttScore >= beta) return ttScore;
        }

        bestMoveTT.from = tte->move_from;
        bestMoveTT.to = tte->move_to;
        bestMoveTT.promoted = tte->move_prom;
    }

    int inCheck = SqAttacked(pos->king_sq[pos->side], (pos->side ^ 1), pos);
    int oldAlpha = alpha;
    
    int rawEval = TT_EVAL_NONE;
    int score = -INF;
    // On ne fait le "Stand-Pat" QUE si le roi n'est pas en échec
    if (!inCheck) {
        rawEval = (ttHit && ttEval != TT_EVAL_NONE) ? ttEval : Evaluate(pos);
        score = AdjustEvalWithCorrHist(pos, NULL, rawEval);
        if (ttHit && abs(ttScore) < MATE_SCORE - MAX_DEPTH) {
            if (ttFlag == 0 || (ttFlag == 2 && ttScore > score) || (ttFlag == 1 && ttScore < score)) {
                score = ttScore;
            }
        }
        if(score >= beta) {
            if (!(MaxQDepth > 0 && qply > 0)) {
                StoreTT(pos->posKey, 0, score, rawEval, 2, bestMoveTT, pos->ply);
            }
            return score;
        }
        if(score > alpha) alpha = score;
    }
    
    Move moves[MAX_MOVES];
    int count = 0;
    
    // Si on est en échec, il faut générer TOUS les coups pour trouver une parade
    if (inCheck) {
        GenerateMoves(pos, moves, &count);
    } else {
        GenerateCaptures(pos, moves, &count);
    }
    
    // MVV-LVA Move Ordering in QSearch + TT move bonus
    int moveScores[MAX_MOVES];
    for(int i=0; i<count; ++i) {
        if(moves[i].from == bestMoveTT.from && moves[i].to == bestMoveTT.to && moves[i].promoted == bestMoveTT.promoted) {
            moveScores[i] = 1000000;
        } else if(moves[i].promoted != EMPTY) {
            moveScores[i] = 200000 + moves[i].promoted;
        } else if(moves[i].capture != EMPTY) {
            int pType = pos->board[moves[i].from];
            int attacker = (pType != EMPTY) ? (pType % 6) : P;
            moveScores[i] = 100000 + MvvLva[attacker][moves[i].capture % 6];
        } else {
            moveScores[i] = History[pos->side][moves[i].from][moves[i].to];
        }
    }
    
    int bestScore = score;
    Move bestMove = bestMoveTT;
    int legalMoves = 0;
    for(int i=0; i<count; ++i) {
        int maxS = -2000000000; int maxI = i;
        for(int j=i; j<count; ++j) {
            if(moveScores[j] > maxS) { maxS = moveScores[j]; maxI = j; }
        }
        Move temp = moves[i]; moves[i] = moves[maxI]; moves[maxI] = temp;
        int tempS = moveScores[i]; moveScores[i] = moveScores[maxI]; moveScores[maxI] = tempS;
        
        // Delta Pruning : Uniquement hors échec
        if (!inCheck && moves[i].promoted == EMPTY && moves[i].move_type != 1) {
            int capVal = PieceValuesMG[moves[i].capture % 6];
            if (score + capVal + 200 < alpha) {
                continue;
            }
        }
        
        // SEE Pruning : Prune losing captures in Quiescence
        if (!inCheck && moves[i].promoted == EMPTY && !SEE(pos, moves[i], 0)) {
            continue;
        }

        Move move = moves[i];
        if(!MakeMove(pos, move)) continue;
        PrefetchTT(pos->posKey);
        legalMoves++;
        int val = -Quiescence(pos, -beta, -alpha, qply + 1);
        TakeMove(pos, move);
        
        if(StopSearch) return 0;
        
        if(val > bestScore) {
            bestScore = val;
            bestMove = move;
            if(val > alpha) {
                alpha = val;
                if(val >= beta) {
                    break;
                }
            }
        }
    }
    
    // Si on était en échec et qu'aucun coup n'est légal -> Mat !
    if (inCheck && legalMoves == 0) {
        return -MATE_SCORE + pos->ply;
    }
    
    int flag = 1; // Upper bound
    if (bestScore >= beta) flag = 2; // Lower bound
    else if (bestScore > oldAlpha) flag = 0; // Exact
    
    if (!(MaxQDepth > 0 && qply > 0)) {
        StoreTT(pos->posKey, 0, bestScore, rawEval, flag, bestMove, pos->ply);
    }
    return bestScore;
}

int Negamax(Board *pos, int depth, int alpha, int beta, int allow_null, int cutNode, SearchStack *ss, Move* pv) {
    // Init PV
    pv[0].from = NO_SQ; // Null move terminator
    
    if(StopSearch) return 0;
    Nodes++;
    
    if (pos->ply > 0 && (IsRepetition(pos) || IsInsufficientMaterial(pos))) {
        return DrawScore(pos);
    }

    int inCheck = SqAttacked(pos->king_sq[pos->side], (pos->side^1), pos);
    int isPvNode = (beta - alpha > 1);
    int excluded = (ss->excludedMove.from != NO_SQ);

    if (pos->ply > 0 && pos->fiftyMove >= 100) {
        if (inCheck && !HasLegalMove(pos)) {
            return -MATE_SCORE + pos->ply;
        }
        return DrawScore(pos);
    }

    if (pos->ply >= MAX_DEPTH - 1 || pos->hisPly >= 1023) {
        return Evaluate(pos);
    }
    
    // Check Extension (étendue à tous les nœuds pour ne pas rater les combinaisons)
    if(inCheck && !excluded && pos->ply < MAX_DEPTH - 1) {
        depth++;
    }

    if(depth <= 0) return Quiescence(pos, alpha, beta, 0);
    
    CheckTime();
    
    // TT Probe (skipped during singular excluded-move searches)
    TTEntry* tte = excluded ? NULL : ProbeTT(pos->posKey);
    Move bestMoveTT = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    int ttHit = 0;
    int ttScore = 0;
    int ttFlag = 0;
    int ttDepth = 0;
    int ttEval = TT_EVAL_NONE;
    if(tte) {
        ttHit = 1;
        ttFlag = tte->flag;
        ttDepth = tte->depth;
        ttEval = tte->eval;
        int score = tte->score;
        if (score > 30000 - MAX_DEPTH) {
            score = MATE_SCORE + (score - 30000) - pos->ply;
        } else if (score < -30000 + MAX_DEPTH) {
            score = -MATE_SCORE + (score - (-30000)) + pos->ply;
        } else if (score > MATE_SCORE - MAX_DEPTH) {
            score -= pos->ply;
        } else if (score < -MATE_SCORE + MAX_DEPTH) {
            score += pos->ply;
        }
        ttScore = score;

        if(tte->depth >= depth) {
            if(!isPvNode) {
                if(ttFlag == 0) return ttScore;
                if(ttFlag == 1 && ttScore <= alpha) return ttScore;
                if(ttFlag == 2 && ttScore >= beta) return ttScore;
            }
        }
        bestMoveTT.from = tte->move_from;
        bestMoveTT.to = tte->move_to;
        bestMoveTT.promoted = tte->move_prom;
    }

    // Internal Iterative Reduction (IIR)
    if (!excluded && (isPvNode || cutNode) && bestMoveTT.from == NO_SQ && depth >= 4) {
        depth--;
    }

    int ttMoveIsTactical = 0;
    if (bestMoveTT.from != NO_SQ) {
        if (bestMoveTT.promoted != EMPTY || 
            pos->board[bestMoveTT.to] != EMPTY || 
            (pos->enPas != NO_SQ && bestMoveTT.to == pos->enPas && (pos->board[bestMoveTT.from] % 6 == P))) {
            ttMoveIsTactical = 1;
        }
    }
    
    // Vérification anti-Zugzwang (on s'assure qu'il reste autre chose que des Pions)
    int has_major_pieces = 0;
    for(int p = 1; p <= 4; ++p) { // Cavaliers, Fous, Tours, Dames
        if(pos->pieces[pos->side == WHITE ? p : p + 6]) {
            has_major_pieces = 1;
            break;
        }
    }

    int rawEval = TT_EVAL_NONE;
    int static_eval = -INF;
    int eval = -INF;
    if (excluded) {
        static_eval = ss->staticEval;
        eval = static_eval;
    } else if (!inCheck) {
        rawEval = (ttHit && ttEval != TT_EVAL_NONE) ? ttEval : Evaluate(pos);
        static_eval = AdjustEvalWithCorrHist(pos, ss, rawEval);
        eval = static_eval;
        if (ttHit && abs(ttScore) < MATE_SCORE - MAX_DEPTH) {
            if (ttFlag == 0 || (ttFlag == 2 && ttScore > eval) || (ttFlag == 1 && ttScore < eval)) {
                eval = ttScore;
            }
        }
        ss->staticEval = static_eval;
    } else {
        ss->staticEval = -INF;
    }

    int improving = 0;
    if (!inCheck) {
        if (ss[-2].staticEval != -INF) {
            improving = (static_eval > ss[-2].staticEval);
        } else if (ss[-4].staticEval != -INF) {
            improving = (static_eval > ss[-4].staticEval);
        }
    }

    // Razoring
    if (!excluded && !isPvNode && !inCheck && depth <= 3 && abs(alpha) < MATE_SCORE - MAX_DEPTH) {
        int razorMargin = 250 + 150 * depth;
        if (eval + razorMargin <= alpha) {
            int qScore = Quiescence(pos, alpha, alpha + 1, 0);
            if (qScore <= alpha) {
                return qScore;
            }
        }
    }

    // Reverse Futility Pruning (RFP)
    if (!excluded && !isPvNode && !inCheck && depth <= 5 && allow_null && abs(beta) < MATE_SCORE - MAX_DEPTH) {
        int margin = 120 * depth - (improving && depth > 1 ? 40 : 0);
        if (eval - margin >= beta) {
            return eval - margin;
        }
    }

    // Null Move Pruning (eval-scaled R + high-depth verification search)
    if(!excluded && !isPvNode && allow_null && pos->ply > 0 && pos->ply >= NmpMinPly &&
       depth >= 3 && !inCheck && has_major_pieces && eval >= beta &&
       abs(beta) < MATE_SCORE - MAX_DEPTH && pos->hisPly < 1023) {
        // Make Null
        int savedEnPas = pos->enPas;
        int savedFifty = pos->fiftyMove;
        U64 savedKey = pos->posKey;
        
        pos->historyPosKey[pos->hisPly] = pos->posKey;
        pos->fiftyMove = 0;
        pos->side ^= 1;
        ss->movedPiece = EMPTY;
        ss->moveTo = NO_SQ;
        ss->contHist = NULL;
        ss[1].doubleExt = ss->doubleExt;
        pos->ply++;
        pos->hisPly++;
        pos->posKey ^= SideKey;
        if(pos->enPas != NO_SQ) {
            pos->posKey ^= EnPasKeys[pos->enPas];
            pos->enPas = NO_SQ;
        }
        PrefetchTT(pos->posKey);
        
        // Record lazy no-op delta for null move instead of eagerly copying accumulator
        if (NNUE_Loaded) {
            Accumulator *acc = &pos->accumStack[pos->hisPly];
            acc->delta.numSub = 0;
            acc->delta.numAdd = 0;
            acc->computed[WHITE] = 0;
            acc->computed[BLACK] = 0;
        }
        
        Move nullPv[MAX_DEPTH]; // Dummy
        nullPv[0].from = NO_SQ;
        
        int evalMargin = (eval - beta) / 200;
        if (evalMargin > 3) evalMargin = 3;
        if (evalMargin < 0) evalMargin = 0;
        int R = 3 + depth / 4 + evalMargin;
        int val = -Negamax(pos, depth - 1 - R, -beta, -beta + 1, 0, !cutNode, ss + 1, nullPv);
        
        // Undo null
        pos->side ^= 1;
        pos->ply--;
        pos->hisPly--;
        pos->enPas = savedEnPas;
        pos->fiftyMove = savedFifty;
        pos->posKey = savedKey;
        
        if(StopSearch) return 0;
        if(val >= beta) {
            if (val >= MATE_SCORE - MAX_DEPTH) val = beta;
            if (depth < 12 || NmpMinPly > 0) {
                return val;
            }
            // High-depth verification search to guard against endgame zugzwang
            NmpMinPly = pos->ply + (3 * (depth - R)) / 4;
            Move verifPv[MAX_DEPTH];
            verifPv[0].from = NO_SQ;
            int v = Negamax(pos, depth - R, beta - 1, beta, 0, cutNode, ss, verifPv);
            NmpMinPly = 0;
            if (StopSearch) return 0;
            if (v >= beta) {
                return val;
            }
        }
    }
    
    Move moves[MAX_MOVES];
    int count = 0;
    GenerateMoves(pos, moves, &count);
    
    if(count == 0) {
        if(inCheck) return -MATE_SCORE + pos->ply;
        return 0; // Stalemate
    }
    
    // Deferred Move Ordering: place TT move at index 0 and skip scoring other moves if it cuts off
    int moveScores[MAX_MOVES];
    int hasTTMoveInList = 0;
    int movesScored = 0;
    if (bestMoveTT.from != NO_SQ) {
        for (int i = 0; i < count; ++i) {
            if (moves[i].from == bestMoveTT.from && moves[i].to == bestMoveTT.to && moves[i].promoted == bestMoveTT.promoted) {
                if (i != 0) {
                    Move tmp = moves[0];
                    moves[0] = moves[i];
                    moves[i] = tmp;
                }
                moveScores[0] = 2000000;
                hasTTMoveInList = 1;
                break;
            }
        }
    }
    
    // Search Loop
    int bestScore = -INF;
    int movesSearched = 0;
    int movesPruned = 0;
    Move bestMove = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    int flag = 1; // Alpha
    
    Move quietMovesSearched[MAX_MOVES];
    int quietPiecesSearched[MAX_MOVES];
    int quietCount = 0;

    Move capMovesSearched[MAX_MOVES];
    int capPiecesSearched[MAX_MOVES];
    int capCount = 0;
    
    Move childPv[MAX_DEPTH];
    
    for(int i=0; i<count; ++i) {
        if (!(i == 0 && hasTTMoveInList)) {
            if (!movesScored) {
                const int16_t (*ch1)[64] = ss[-1].contHist;
                const int16_t (*ch2)[64] = ss[-2].contHist;
                const int16_t (*ch4)[64] = ss[-4].contHist;
                const Move k0 = KillerMoves[pos->ply][0];
                const Move k1 = KillerMoves[pos->ply][1];
                for (int m = i; m < count; ++m) {
                    if (moves[m].promoted != EMPTY) {
                        moveScores[m] = 150000 + moves[m].promoted;
                    } else if (moves[m].capture != EMPTY) {
                        int mp = pos->board[moves[m].from];
                        int attacker = (mp != EMPTY) ? (mp % 6) : P;
                        int victim = moves[m].capture % 6;
                        int capHist = (mp >= P && mp <= k) ? CapHist[mp][moves[m].to][victim] : 0;
                        if (SEE(pos, moves[m], -capHist / 64)) {
                            moveScores[m] = 100000 + MvvLva[attacker][victim] + capHist / 8;
                        } else {
                            moveScores[m] = -100000 + MvvLva[attacker][victim] + capHist / 8;
                        }
                    } else if (moves[m].from == k0.from && moves[m].to == k0.to) {
                        moveScores[m] = 90000;
                    } else if (moves[m].from == k1.from && moves[m].to == k1.to) {
                        moveScores[m] = 80000;
                    } else {
                        int mp = pos->board[moves[m].from];
                        int hScore = History[pos->side][moves[m].from][moves[m].to];
                        if (mp >= P && mp <= k) {
                            int to = moves[m].to;
                            if (ch1) hScore += ch1[mp][to];
                            if (ch2) hScore += ch2[mp][to];
                            if (ch4) hScore += ch4[mp][to];
                        }
                        if (hScore > 70000) hScore = 70000;
                        else if (hScore < -70000) hScore = -70000;
                        moveScores[m] = hScore;
                    }
                }
                movesScored = 1;
            }
            // Selection Sort one by one
            int maxS = -2000000000; int maxI = i;
            for(int j=i; j<count; ++j) {
                if(moveScores[j] > maxS) { maxS = moveScores[j]; maxI = j; }
            }
            if (maxI != i) {
                Move temp = moves[i]; moves[i] = moves[maxI]; moves[maxI] = temp;
                int tempS = moveScores[i]; moveScores[i] = moveScores[maxI]; moveScores[maxI] = tempS;
            }
        }
        
        Move move = moves[i];
        if (excluded && move.from == ss->excludedMove.from &&
            move.to == ss->excludedMove.to && move.promoted == ss->excludedMove.promoted) {
            continue;
        }

        int isQuiet = (move.capture == EMPTY && move.promoted == EMPTY);
        int movedPiece = pos->board[move.from];
        int isKiller = (move.from == KillerMoves[pos->ply][0].from && move.to == KillerMoves[pos->ply][0].to) ||
                       (move.from == KillerMoves[pos->ply][1].from && move.to == KillerMoves[pos->ply][1].to);

        // Search-level booster for attacking personalities (king-zone & enemy-flank pawn pushes)
        int isKingAttackMove = 0;
        if (ActivePersonality->kingAttack > 0 && pos->side == RootSide) {
            int eksq = (int)pos->king_sq[pos->side ^ 1];
            if (eksq >= 0 && eksq < 64) {
                int ekf = eksq % 8;
                int toF = move.to % 8;
                int finalPiece = (move.promoted != EMPTY) ? move.promoted : movedPiece;
                if ((KingAttacks[eksq] & SetMask[move.to]) ||
                    ((finalPiece == P || finalPiece == p) && abs(toF - ekf) <= 1)) {
                    isKingAttackMove = 1;
                }
            }
        }

        int canPrune = !isPvNode && !inCheck && movesSearched > 0 &&
                       bestScore > -MATE_SCORE + MAX_DEPTH && abs(alpha) < MATE_SCORE - MAX_DEPTH;

        if (canPrune) {
            // LMP (tighter when not improving)
            if (depth <= 4 && isQuiet) {
                int lmpThreshold = (3 + depth * depth) / (2 - improving);
                if (movesSearched >= lmpThreshold) {
                    movesPruned = 1;
                    continue;
                }
            }

            // Forward Futility Pruning (depth <= 3, reasonable margin, spare killers)
            if (depth <= 3 && !isKiller && !isKingAttackMove && isQuiet) {
                int futilityMargin = 100 + 100 * depth;
                if (eval + futilityMargin <= alpha) {
                    movesPruned = 1;
                    continue;
                }
            }

            // Quiet History Pruning (low depth)
            if (depth <= 2 && !isKiller && !isKingAttackMove && isQuiet) {
                int qHist = GetQuietHist(pos->side, movedPiece, move.from, move.to, ss);
                if (qHist < -4000 * depth) {
                    movesPruned = 1;
                    continue;
                }
            }

            // SEE Pruning (quadratic for quiets, linear for captures adjusted by CapHist, exclude promotions)
            if (depth <= 5 && !isKiller && move.promoted == EMPTY) {
                int capHist = (!isQuiet && movedPiece >= P && movedPiece <= k && move.capture != EMPTY)
                              ? CapHist[movedPiece][move.to][move.capture % 6] : 0;
                int seeThreshold = isQuiet
                                 ? (-20 * depth * depth) : (-100 * depth - capHist / 32);
                if (!SEE(pos, move, seeThreshold)) {
                    movesPruned = 1;
                    continue;
                }
            }
        }

        // Singular Extensions + Multi-Cut + Negative Extensions
        int extension = 0;
        if (!excluded && pos->ply > 0 && depth >= 7 &&
            ttHit && ttDepth >= depth - 3 && ttFlag != 1 &&
            abs(ttScore) < MATE_SCORE - MAX_DEPTH &&
            move.from == bestMoveTT.from && move.to == bestMoveTT.to && move.promoted == bestMoveTT.promoted) {
            // Confirm legality of TT move before running singular search
            if (!MakeMove(pos, move)) continue;
            TakeMove(pos, move);

            int sBeta = ttScore - 2 * depth;
            if (sBeta < -MATE_SCORE + MAX_DEPTH + 1) sBeta = -MATE_SCORE + MAX_DEPTH + 1;
            int sDepth = (depth - 1) / 2;

            ss->excludedMove = move;
            Move singPv[MAX_DEPTH];
            singPv[0].from = NO_SQ;
            int sScore = Negamax(pos, sDepth, sBeta - 1, sBeta, 0, cutNode, ss, singPv);
            ss->excludedMove.from = NO_SQ;

            if (StopSearch) return 0;

            if (sScore < sBeta) {
                extension = 1;
                if (!isPvNode && sScore < sBeta - 25 && ss->doubleExt <= 6) {
                    extension = 2;
                }
            } else if (sBeta >= beta) {
                return sBeta; // Multi-Cut
            } else if (ttScore >= beta) {
                extension = -1; // Negative extension
            }
        }

        if(!MakeMove(pos, move)) continue;
        PrefetchTT(pos->posKey);
        
        // Détecter si le coup joué donne échec
        int givesCheck = SqAttacked(pos->king_sq[pos->side], (pos->side ^ 1), pos);
        
        ss->movedPiece = movedPiece;
        ss->moveTo = move.to;
        ss->contHist = (movedPiece >= P && movedPiece <= k) ? ContHist[movedPiece][move.to] : NULL;
        ss[1].doubleExt = ss->doubleExt + (extension == 2);

        movesSearched++;
        if (isQuiet) {
            quietMovesSearched[quietCount] = move;
            quietPiecesSearched[quietCount] = movedPiece;
            quietCount++;
        } else if (move.capture != EMPTY) {
            capMovesSearched[capCount] = move;
            capPiecesSearched[capCount] = movedPiece;
            capCount++;
        }
        childPv[0].from = NO_SQ;

        int newDepth = depth - 1 + extension;
        if (newDepth >= MAX_DEPTH - 1) newDepth = MAX_DEPTH - 2;

        uint64_t nodesBeforeMove = (pos->ply == 0) ? Nodes : 0;
        
        int score;
        if(movesSearched == 1) {
            // Full window search for first move
            score = -Negamax(pos, newDepth, -beta, -alpha, 1, isPvNode ? 0 : !cutNode, ss + 1, childPv);
        } else {
            // Late Move Reduction (LMR) + Principal Variation Search (PVS)
            int reduction = 0;
            int isBadCapture = (!isQuiet && move.promoted == EMPTY && moveScores[i] < 0);
            if(depth >= 3 && movesSearched > (isPvNode ? 4 : 2) && (isQuiet || isBadCapture) && !inCheck && !givesCheck) {
                int d = (depth < MAX_DEPTH) ? depth : MAX_DEPTH - 1;
                int m = (movesSearched < MAX_MOVES) ? movesSearched : MAX_MOVES - 1;
                if (isQuiet) {
                    reduction = LmrTable[d][m];

                    if (isPvNode) reduction--;

                    if (cutNode) reduction += 2;

                    if (!improving) reduction++;

                    if (ttMoveIsTactical) reduction++;

                    if (isKiller) {
                        reduction--;
                    }

                    if (isKingAttackMove) {
                        reduction--;
                    }

                    int qHist = GetQuietHist(pos->side ^ 1, movedPiece, move.from, move.to, ss);
                    int histReduction = qHist / 8192;
                    if (histReduction > 2) histReduction = 2;
                    if (histReduction < -2) histReduction = -2;
                    reduction -= histReduction;
                } else {
                    // Bad-capture LMR scaled by capture history
                    reduction = LmrTable[d][m] / 2;
                    if (cutNode) reduction++;
                    if (!improving) reduction++;
                    int capHist = (movedPiece >= P && movedPiece <= k && move.capture != EMPTY)
                                  ? CapHist[movedPiece][move.to][move.capture % 6] : 0;
                    int capRed = capHist / 8192;
                    if (capRed > 1) capRed = 1;
                    if (capRed < -1) capRed = -1;
                    reduction -= capRed;
                }

                if (reduction < 0) reduction = 0;
                if (reduction > newDepth - 1) reduction = (newDepth > 1) ? (newDepth - 1) : 0;
            }
            
            // Step 1: Zero-Window search with reduction
            score = -Negamax(pos, newDepth - reduction, -alpha - 1, -alpha, 1, 1, ss + 1, childPv);
            
            // Step 2: Deeper/shallower re-search if reduced search beat alpha
            if(score > alpha && reduction > 0) {
                int doDeeper = (score > bestScore + 50 + 2 * newDepth) ? 1 : 0;
                int doShallower = (score < bestScore + newDepth) ? 1 : 0;
                int reDepth = newDepth + doDeeper - doShallower;
                if (reDepth >= MAX_DEPTH - 1) reDepth = MAX_DEPTH - 2;
                if (reDepth > newDepth - reduction) {
                    childPv[0].from = NO_SQ;
                    score = -Negamax(pos, reDepth, -alpha - 1, -alpha, 1, !cutNode, ss + 1, childPv);
                }
            }
            
            // Step 3: Full window search if move beat alpha and did not already fail high
            if(score > alpha && score < beta) {
                childPv[0].from = NO_SQ;
                score = -Negamax(pos, newDepth, -beta, -alpha, 1, 0, ss + 1, childPv);
            }
        }
        
        TakeMove(pos, move);
        if (pos->ply == 0) {
            RootMoveNodes[move.from][move.to] += (Nodes - nodesBeforeMove);
        }
        
        if(StopSearch) return 0;
        
        if(score > bestScore) {
            bestScore = score;
            if(score > alpha) {
                bestMove = move;
                alpha = score;
                flag = 0; // Exact
                
                // Update PV
                pv[0] = move;
                // Copy child PV
                int j = 0;
                while(childPv[j].from != NO_SQ && j < MAX_DEPTH - 2) {
                    pv[j+1] = childPv[j];
                    j++;
                }
                pv[j+1].from = NO_SQ; // Terminator
                
                if(alpha >= beta) {
                    int bonus = 250 * depth - 150;
                    if (bonus > 2000) bonus = 2000;
                    if (bonus < 50) bonus = 50;

                    if(isQuiet) {
                        if (move.from != KillerMoves[pos->ply][0].from || move.to != KillerMoves[pos->ply][0].to) {
                            KillerMoves[pos->ply][1] = KillerMoves[pos->ply][0];
                            KillerMoves[pos->ply][0] = move;
                        }
                        
                        UpdateQuietHist(pos->side, movedPiece, move.from, move.to, ss, bonus);
                        
                        for (int k = 0; k < quietCount; k++) {
                            if (quietMovesSearched[k].from == move.from && quietMovesSearched[k].to == move.to) continue;
                            UpdateQuietHist(pos->side, quietPiecesSearched[k], quietMovesSearched[k].from, quietMovesSearched[k].to, ss, -bonus);
                        }
                    } else if (move.capture != EMPTY && movedPiece >= P && movedPiece <= k) {
                        UpdateHist16(&CapHist[movedPiece][move.to][move.capture % 6], bonus);
                    }

                    // Penalize previously tried captures that failed to cause a cutoff
                    for (int k = 0; k < capCount; k++) {
                        if (capMovesSearched[k].from == move.from && capMovesSearched[k].to == move.to &&
                            capMovesSearched[k].promoted == move.promoted) continue;
                        int cp = capPiecesSearched[k];
                        if (cp >= P && cp <= k) {
                            UpdateHist16(&CapHist[cp][capMovesSearched[k].to][capMovesSearched[k].capture % 6], -bonus);
                        }
                    }
                    flag = 2; // Beta
                    break;
                }
            }
        }
    }
    
    if(movesSearched == 0) {
        if (excluded) return alpha;
        if(inCheck) return -MATE_SCORE + pos->ply;
        return 0; // Stalemate
    }
    
    int ttScoreOut = (flag == 1 && movesPruned && bestScore < alpha) ? alpha : bestScore;
    if (!excluded) {
        int bestIsQuietOrNone = (bestMove.from == NO_SQ) || (bestMove.capture == EMPTY && bestMove.promoted == EMPTY);
        if (!inCheck && bestIsQuietOrNone && abs(ttScoreOut) < MATE_SCORE - MAX_DEPTH &&
            (flag == 0 ||
             (flag == 2 && ttScoreOut > static_eval) ||
             (flag == 1 && ttScoreOut < static_eval))) {
            UpdateCorrHist(pos, ss, depth, ttScoreOut - static_eval);
        }
        StoreTT(pos->posKey, depth, ttScoreOut, rawEval, flag, bestMove, pos->ply);
    }
    return ttScoreOut;
}

static double RandomUnitDouble(void) {
    static uint64_t rngState = 0;
    uint64_t r = NextRngU64(&rngState);
    return (double)(r >> 11) * (1.0 / 9007199254740992.0);
}

static void PrintMoveUci(Move move) {
    const char *files = "abcdefgh";
    const char *ranks = "12345678";
    printf("%c%c%c%c", files[move.from % 8], ranks[move.from / 8],
           files[move.to % 8], ranks[move.to / 8]);
    if (move.promoted != EMPTY) {
        char pChar = 'q';
        if (move.promoted == N || move.promoted == n) pChar = 'n';
        else if (move.promoted == R || move.promoted == r) pChar = 'r';
        else if (move.promoted == B || move.promoted == b) pChar = 'b';
        printf("%c", pChar);
    }
}

static void PrintUciScore(int score) {
    if (score > MATE_SCORE - MAX_DEPTH) {
        int plies = MATE_SCORE - score;
        int moves = (plies + 1) / 2;
        if (moves < 1) moves = 1;
        printf("score mate %d", moves);
    } else if (score < -MATE_SCORE + MAX_DEPTH) {
        int plies = MATE_SCORE + score;
        int moves = (plies + 1) / 2;
        if (moves < 1) moves = 1;
        printf("score mate -%d", moves);
    } else {
        printf("score cp %d", score);
    }
}

static double CpToWdl(int cp) {
    if (cp > 4000) cp = 4000;
    if (cp < -4000) cp = -4000;
    return 1.0 / (1.0 + exp(-(double)cp / 400.0));
}

static int WdlFloorCp(int bestScore, double tempWdl) {
    int mateFloor = -MATE_SCORE + MAX_DEPTH + 100;
    double targetWdl = CpToWdl(bestScore) - 4.0 * tempWdl;
    int floorCp;
    if (targetWdl <= 0.01) {
        floorCp = bestScore - 600;
    } else {
        if (targetWdl >= 0.999999) targetWdl = 0.999999;
        int rawFloor = (int)floor(400.0 * log(targetWdl / (1.0 - targetWdl)));
        int drop = bestScore - rawFloor;
        if (drop < 150) drop = 150;
        if (drop > 600) drop = 600;
        floorCp = bestScore - drop;
    }
    if (floorCp < mateFloor) floorCp = mateFloor;
    if (floorCp > bestScore) floorCp = bestScore;
    return floorCp;
}

typedef struct {
    Move move;
    int score;
    Move pv[MAX_DEPTH];
} RootCandidate;

static int SameMove(Move a, Move b) {
    return a.from == b.from && a.to == b.to && a.promoted == b.promoted;
}

static int ScoreRootMove(const Board *pos, Move move) {
    if (move.promoted != EMPTY) {
        return 150000 + move.promoted;
    }
    if (move.capture != EMPTY) {
        int pType = pos->board[move.from];
        int attacker = (pType != EMPTY) ? (pType % 6) : P;
        return 100000 + MvvLva[attacker][move.capture % 6];
    }
    int hScore = History[pos->side][move.from][move.to];
    return (hScore > 70000) ? 70000 : hScore;
}

static int CollectLegalRootMoves(Board *pos, Move *legalMoves, int *moveOrderScores) {
    Move rawMoves[MAX_MOVES];
    int rawCount = 0;
    GenerateMoves(pos, rawMoves, &rawCount);

    int numLegal = 0;
    for (int i = 0; i < rawCount; ++i) {
        if (MakeMove(pos, rawMoves[i])) {
            TakeMove(pos, rawMoves[i]);
            legalMoves[numLegal] = rawMoves[i];
            moveOrderScores[numLegal] = ScoreRootMove(pos, rawMoves[i]);
            numLegal++;
        }
    }
    return numLegal;
}

static void SortMovesByScore(Move *moves, int *scores, int count) {
    for (int i = 0; i < count - 1; ++i) {
        int bestIdx = i;
        for (int j = i + 1; j < count; ++j) {
            if (scores[j] > scores[bestIdx]) bestIdx = j;
        }
        if (bestIdx != i) {
            Move tm = moves[i];
            moves[i] = moves[bestIdx];
            moves[bestIdx] = tm;
            int ts = scores[i];
            scores[i] = scores[bestIdx];
            scores[bestIdx] = ts;
        }
    }
}

static void SortCandidatesDesc(RootCandidate *cands, int count) {
    for (int i = 1; i < count; ++i) {
        RootCandidate key = cands[i];
        int j = i - 1;
        while (j >= 0 && cands[j].score < key.score) {
            cands[j + 1] = cands[j];
            j--;
        }
        cands[j + 1] = key;
    }
}

static Move PickLimitedStrengthMove(const Board *pos, const RootCandidate *cands, int numCands,
                                    int uciElo, double tempWdl) {
    Move empty = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    if (numCands <= 0) return empty;
    if (numCands == 1 || tempWdl <= 0.0) return cands[0].move;

    int bestScore = cands[0].score;
    if (bestScore > MATE_SCORE - MAX_DEPTH || bestScore < -MATE_SCORE + MAX_DEPTH) {
        return cands[0].move;
    }

    double effTempWdl = tempWdl;
    if (numCands >= 2 && pos->hisPly > 0) {
        int lastToSq = (pos->historyMove[pos->hisPly - 1] >> 6) & 63;
        if (cands[0].move.to == lastToSq && cands[0].move.capture != EMPTY &&
            (cands[0].score - cands[1].score) >= 150) {
            if (uciElo >= 1500) {
                return cands[0].move;
            } else {
                effTempWdl /= 4.0;
            }
        }
    }

    double bestWdl = CpToWdl(bestScore);
    double weights[MAX_MOVES];
    double sumWeights = 0.0;
    for (int i = 0; i < numCands; ++i) {
        if (cands[i].score < -MATE_SCORE + MAX_DEPTH) {
            weights[i] = 0.0;
            continue;
        }
        double wdlDiff = bestWdl - CpToWdl(cands[i].score);
        if (wdlDiff < 0.0) wdlDiff = 0.0;
        weights[i] = exp(-wdlDiff / effTempWdl);
        sumWeights += weights[i];
    }

    if (sumWeights <= 0.0) return cands[0].move;

    double r = RandomUnitDouble() * sumWeights;
    double accum = 0.0;
    for (int i = 0; i < numCands; ++i) {
        accum += weights[i];
        if (r < accum) {
            return cands[i].move;
        }
    }
    return cands[0].move;
}

static Move SearchRootWindowed(Board *pos, int maxDepth, long optTime, const StrengthParams *params) {
    Move legalMoves[MAX_MOVES];
    int moveOrderScores[MAX_MOVES];
    int numLegal = CollectLegalRootMoves(pos, legalMoves, moveOrderScores);

    Move empty = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    if (numLegal == 0) return empty;
    if (numLegal == 1) return legalMoves[0];

    RootCandidate completedCands[MAX_MOVES];
    int numCompleted = 0;
    Move pass1Best = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};

    int inCheckRoot = SqAttacked(pos->king_sq[pos->side], pos->side ^ 1, pos);
    int rootEval = inCheckRoot ? -INF : Evaluate(pos);

    for (int d = 1; d <= maxDepth; ++d) {
        CurrentSearchDepth = d;
        ResetSearchStack();
        SearchStack *rootSS = &SearchStackBuf[4];
        rootSS->staticEval = rootEval;
        SortMovesByScore(legalMoves, moveOrderScores, numLegal);

        // Pass 1: Single-PV Root Search
        int alpha = -INF;
        int beta = INF;
        int bestIdx = -1;
        int bestScore = -INF;
        Move bestPv[MAX_DEPTH];
        bestPv[0].from = NO_SQ;

        for (int m = 0; m < numLegal; ++m) {
            int mp = pos->board[legalMoves[m].from];
            if (!MakeMove(pos, legalMoves[m])) continue;

            rootSS->movedPiece = mp;
            rootSS->moveTo = legalMoves[m].to;
            rootSS->contHist = (mp >= P && mp <= k) ? ContHist[mp][legalMoves[m].to] : NULL;

            Move childPv[MAX_DEPTH];
            childPv[0].from = NO_SQ;
            int score;
            if (bestIdx == -1) {
                score = -Negamax(pos, d - 1, -beta, -alpha, 1, 0, rootSS + 1, childPv);
            } else {
                score = -Negamax(pos, d - 1, -alpha - 1, -alpha, 1, 1, rootSS + 1, childPv);
                if (!StopSearch && score > alpha && score < beta) {
                    childPv[0].from = NO_SQ;
                    score = -Negamax(pos, d - 1, -beta, -alpha, 1, 0, rootSS + 1, childPv);
                }
            }

            TakeMove(pos, legalMoves[m]);
            if (StopSearch) {
                if (d == 1 && bestIdx != -1) {
                    pass1Best = legalMoves[bestIdx];
                }
                break;
            }

            if (score > bestScore) {
                bestScore = score;
                bestIdx = m;
                alpha = score;
                bestPv[0] = legalMoves[m];
                int j = 0;
                while (childPv[j].from != NO_SQ && j < MAX_DEPTH - 2) {
                    bestPv[j + 1] = childPv[j];
                    j++;
                }
                bestPv[j + 1].from = NO_SQ;
            }
        }

        if (StopSearch || bestIdx == -1) {
            break;
        }
        if (d == 1) {
            pass1Best = legalMoves[bestIdx];
        }

        // Pass 2: Single-Pass Windowed Candidate Search
        RootCandidate currentCands[MAX_MOVES];
        int numCurrent = 0;
        currentCands[0].move = legalMoves[bestIdx];
        currentCands[0].score = bestScore;
        memcpy(currentCands[0].pv, bestPv, sizeof(bestPv));
        numCurrent = 1;

        if (bestScore <= MATE_SCORE - MAX_DEPTH && bestScore >= -MATE_SCORE + MAX_DEPTH) {
            int floorScore = WdlFloorCp(bestScore, params->tempWdl);
            for (int m = 0; m < numLegal; ++m) {
                if (m == bestIdx) continue;
                int mp = pos->board[legalMoves[m].from];
                if (!MakeMove(pos, legalMoves[m])) continue;

                rootSS->movedPiece = mp;
                rootSS->moveTo = legalMoves[m].to;
                rootSS->contHist = (mp >= P && mp <= k) ? ContHist[mp][legalMoves[m].to] : NULL;

                Move childPv[MAX_DEPTH];
                childPv[0].from = NO_SQ;
                int score = -Negamax(pos, d - 1, -(bestScore + 1), -(floorScore - 1), 1, 0, rootSS + 1, childPv);
                if (!StopSearch && score >= bestScore + 1) {
                    childPv[0].from = NO_SQ;
                    score = -Negamax(pos, d - 1, -INF, -(floorScore - 1), 1, 0, rootSS + 1, childPv);
                }

                TakeMove(pos, legalMoves[m]);
                if (StopSearch) break;

                if (score >= floorScore && numCurrent < MAX_MOVES) {
                    currentCands[numCurrent].move = legalMoves[m];
                    currentCands[numCurrent].score = score;
                    currentCands[numCurrent].pv[0] = legalMoves[m];
                    int j = 0;
                    while (childPv[j].from != NO_SQ && j < MAX_DEPTH - 2) {
                        currentCands[numCurrent].pv[j + 1] = childPv[j];
                        j++;
                    }
                    currentCands[numCurrent].pv[j + 1].from = NO_SQ;
                    numCurrent++;
                }
            }
        }

        // Discard partial depth results so Softmax never samples an incomplete pass
        if (StopSearch) {
            break;
        }

        SortCandidatesDesc(currentCands, numCurrent);
        memcpy(completedCands, currentCands, (size_t)numCurrent * sizeof(RootCandidate));
        numCompleted = numCurrent;

        for (int m = 0; m < numLegal; ++m) {
            moveOrderScores[m] = ScoreRootMove(pos, legalMoves[m]);
            for (int k = 0; k < numCompleted; ++k) {
                if (SameMove(legalMoves[m], completedCands[k].move)) {
                    moveOrderScores[m] = 2000000 + (numCompleted - k) * 10000 + completedCands[k].score;
                    break;
                }
            }
        }

        long t = GetTimeMs() - StartTime;
        printf("info depth %d ", d);
        PrintUciScore(completedCands[0].score);
        printf(" nodes %llu time %ld pv ", (unsigned long long)Nodes, t);
        for (int j = 0; completedCands[0].pv[j].from != NO_SQ && j < MAX_DEPTH; ++j) {
            PrintMoveUci(completedCands[0].pv[j]);
            printf(" ");
        }
        printf("\n");

        if (MaxNodes > 0 && Nodes >= MaxNodes) break;
        if (t >= optTime && maxDepth > 1) break;
    }

    if (numCompleted > 0) {
        return PickLimitedStrengthMove(pos, completedCands, numCompleted, UciElo, params->tempWdl);
    }
    if (pass1Best.from != NO_SQ) {
        return pass1Best;
    }

    return legalMoves[0];
}

static int IsMoveInCandidates(Move move, const RootCandidate *cands, int numCands) {
    for (int i = 0; i < numCands; ++i) {
        if (SameMove(move, cands[i].move)) return 1;
    }
    return 0;
}

/* Search all legal root moves excluding already-selected MultiPV candidates. */
static int SearchBestRemainingRootMove(Board *pos, int depth, const Move *legalMoves, int numLegal,
                                       const RootCandidate *excluded, int numExcluded,
                                       RootCandidate *outCand, Move *partialBestMove) {
    int alpha = -INF;
    int beta = INF;
    int bestIdx = -1;
    int bestScore = -INF;
    Move bestChildPv[MAX_DEPTH];
    bestChildPv[0].from = NO_SQ;

    SearchStack *rootSS = &SearchStackBuf[4];

    for (int m = 0; m < numLegal; ++m) {
        if (IsMoveInCandidates(legalMoves[m], excluded, numExcluded)) continue;
        int mp = pos->board[legalMoves[m].from];
        if (!MakeMove(pos, legalMoves[m])) continue;

        rootSS->movedPiece = mp;
        rootSS->moveTo = legalMoves[m].to;
        rootSS->contHist = (mp >= P && mp <= k) ? ContHist[mp][legalMoves[m].to] : NULL;

        Move childPv[MAX_DEPTH];
        childPv[0].from = NO_SQ;
        int score;
        if (bestIdx == -1) {
            score = -Negamax(pos, depth - 1, -beta, -alpha, 1, 0, rootSS + 1, childPv);
        } else {
            score = -Negamax(pos, depth - 1, -alpha - 1, -alpha, 1, 1, rootSS + 1, childPv);
            if (!StopSearch && score > alpha && score < beta) {
                childPv[0].from = NO_SQ;
                score = -Negamax(pos, depth - 1, -beta, -alpha, 1, 0, rootSS + 1, childPv);
            }
        }

        TakeMove(pos, legalMoves[m]);
        if (StopSearch) {
            if (partialBestMove && bestIdx != -1) {
                *partialBestMove = legalMoves[bestIdx];
            }
            return 0;
        }

        if (score > bestScore) {
            bestScore = score;
            bestIdx = m;
            alpha = score;
            int j = 0;
            while (childPv[j].from != NO_SQ && j < MAX_DEPTH - 2) {
                bestChildPv[j] = childPv[j];
                j++;
            }
            bestChildPv[j].from = NO_SQ;
        }
    }

    if (bestIdx == -1) return 0;

    outCand->move = legalMoves[bestIdx];
    outCand->score = bestScore;
    outCand->pv[0] = legalMoves[bestIdx];
    int j = 0;
    while (bestChildPv[j].from != NO_SQ && j < MAX_DEPTH - 2) {
        outCand->pv[j + 1] = bestChildPv[j];
        j++;
    }
    outCand->pv[j + 1].from = NO_SQ;
    return 1;
}

static Move SearchRootMultiPV(Board *pos, int maxDepth, long optTime, int multiPV) {
    Move legalMoves[MAX_MOVES];
    int moveOrderScores[MAX_MOVES];
    int numLegal = CollectLegalRootMoves(pos, legalMoves, moveOrderScores);

    Move empty = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    if (numLegal == 0) return empty;
    if (numLegal == 1) {
        CurrentSearchDepth = 1;
        ResetSearchStack();
        SearchStack *rootSS = &SearchStackBuf[4];
        rootSS->staticEval = SqAttacked(pos->king_sq[pos->side], pos->side ^ 1, pos) ? -INF : Evaluate(pos);
        int mp = pos->board[legalMoves[0].from];
        if (MakeMove(pos, legalMoves[0])) {
            rootSS->movedPiece = mp;
            rootSS->moveTo = legalMoves[0].to;
            rootSS->contHist = (mp >= P && mp <= k) ? ContHist[mp][legalMoves[0].to] : NULL;
            Move childPv[MAX_DEPTH];
            childPv[0].from = NO_SQ;
            int score = -Negamax(pos, 0, -INF, INF, 1, 0, rootSS + 1, childPv);
            TakeMove(pos, legalMoves[0]);
            if (!StopSearch) {
                long t = GetTimeMs() - StartTime;
                printf("info depth 1 multipv 1 ");
                PrintUciScore(score);
                printf(" nodes %llu time %ld pv ", (unsigned long long)Nodes, t);
                PrintMoveUci(legalMoves[0]);
                printf(" ");
                for (int j = 0; childPv[j].from != NO_SQ && j < MAX_DEPTH - 1; ++j) {
                    PrintMoveUci(childPv[j]);
                    printf(" ");
                }
                printf("\n");
            }
        }
        return legalMoves[0];
    }

    int targetPV = (multiPV < numLegal) ? multiPV : numLegal;
    if (targetPV < 1) targetPV = 1;

    RootCandidate completedCands[MAX_MOVES];
    int numCompleted = 0;
    Move fallbackMove = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};

    int inCheckRoot = SqAttacked(pos->king_sq[pos->side], pos->side ^ 1, pos);
    int rootEval = inCheckRoot ? -INF : Evaluate(pos);

    for (int d = 1; d <= maxDepth; ++d) {
        CurrentSearchDepth = d;
        ResetSearchStack();
        SearchStackBuf[4].staticEval = rootEval;
        SortMovesByScore(legalMoves, moveOrderScores, numLegal);

        RootCandidate currentCands[MAX_MOVES];
        int numCurrent = 0;
        for (int pvIdx = 0; pvIdx < targetPV; ++pvIdx) {
            Move *partialPtr = (d == 1 && numCurrent == 0) ? &fallbackMove : NULL;
            if (!SearchBestRemainingRootMove(pos, d, legalMoves, numLegal,
                                             currentCands, numCurrent,
                                             &currentCands[numCurrent], partialPtr)) {
                break;
            }
            numCurrent++;
        }

        if (StopSearch || numCurrent < targetPV) {
            if (d == 1 && numCurrent > 0) {
                SortCandidatesDesc(currentCands, numCurrent);
                fallbackMove = currentCands[0].move;
            }
            break;
        }

        SortCandidatesDesc(currentCands, numCurrent);
        memcpy(completedCands, currentCands, (size_t)numCurrent * sizeof(RootCandidate));
        numCompleted = numCurrent;

        for (int m = 0; m < numLegal; ++m) {
            moveOrderScores[m] = ScoreRootMove(pos, legalMoves[m]);
            for (int k = 0; k < numCompleted; ++k) {
                if (SameMove(legalMoves[m], completedCands[k].move)) {
                    moveOrderScores[m] = 2000000 + (numCompleted - k) * 10000 + completedCands[k].score;
                    break;
                }
            }
        }

        long t = GetTimeMs() - StartTime;
        for (int k = 0; k < numCompleted; ++k) {
            printf("info depth %d multipv %d ", d, k + 1);
            PrintUciScore(completedCands[k].score);
            printf(" nodes %llu time %ld pv ", (unsigned long long)Nodes, t);
            for (int j = 0; completedCands[k].pv[j].from != NO_SQ && j < MAX_DEPTH; ++j) {
                PrintMoveUci(completedCands[k].pv[j]);
                printf(" ");
            }
            printf("\n");
        }

        if (MaxNodes > 0 && Nodes >= MaxNodes) break;
        if (t >= optTime && maxDepth > 1) break;
    }

    if (numCompleted > 0) {
        return completedCands[0].move;
    }
    if (fallbackMove.from != NO_SQ) {
        return fallbackMove;
    }

    return legalMoves[0];
}

void SearchPosition(Board *pos, int depth, int wtime, int btime, int winc, int binc, int movestogo, int movetime) {
    int curMyPhase = ComputeSideMinorRookPhase(pos, pos->side);
    int curEnemyPhase = ComputeSideMinorRookPhase(pos, pos->side ^ 1);
    int curMyQueen = __builtin_popcountll(pos->pieces[pos->side == WHITE ? Q : q]);
    int curEnemyQueen = __builtin_popcountll(pos->pieces[pos->side == WHITE ? q : Q]);
    int curMyPawns = __builtin_popcountll(pos->pieces[pos->side == WHITE ? P : p]);

    if (ActivePersonalityId != PERS_STANDARD && LastRootSide != -1) {
        int anchorChanged = (pos->side != LastRootSide);
        if (ActivePersonality->keepPieces != 0 &&
            (curMyPhase != LastRootMyPhase || curEnemyPhase != LastRootEnemyPhase)) {
            anchorChanged = 1;
        }
        if (ActivePersonality->keepQueens != 0 &&
            (curMyQueen != LastRootMyQueen || curEnemyQueen != LastRootEnemyQueen)) {
            anchorChanged = 1;
        }
        if (ActivePersonality->passedPawn >= 50 && ActivePersonality->keepPieces < 0 &&
            curMyPawns != LastRootMyPawns) {
            anchorChanged = 1;
        }
        if (anchorChanged) {
            ClearTT();
        }
    }
    RootSide = pos->side;
    LastRootSide = pos->side;
    RootMyPhase = curMyPhase;
    RootEnemyPhase = curEnemyPhase;
    RootMyQueen = curMyQueen;
    RootEnemyQueen = curEnemyQueen;
    RootMyPawns = curMyPawns;
    LastRootMyPhase = curMyPhase;
    LastRootEnemyPhase = curEnemyPhase;
    LastRootMyQueen = curMyQueen;
    LastRootEnemyQueen = curEnemyQueen;
    LastRootMyPawns = curMyPawns;

    TTAge++;
    StopSearch = 0;
    Nodes = 0;
    MaxNodes = 0;
    MaxQDepth = 0;
    EvalNoiseAmp = 0;
    memset(ActivePieceJitter, 0, sizeof(ActivePieceJitter));
    HasActivePieceJitter = 0;
    CurrentSearchDepth = 0;
    StartTime = GetTimeMs();
    
    // CRITICAL: Reset search tree ply to 0 at the root of every search!
    pos->ply = 0;

    // Warm root accumulator once so child plies always have a computed anchor
    if (NNUE_Loaded) {
        EnsureAccumulatorUpdated(pos, WHITE);
        EnsureAccumulatorUpdated(pos, BLACK);
    }

    // Reset killer moves, search stack, and root node stats between positions
    memset(KillerMoves, 0, sizeof(KillerMoves));
    memset(RootMoveNodes, 0, sizeof(RootMoveNodes));
    ResetSearchStack();

    // Scale history scores down between searches to give priority to recent cutoffs
    for (int s = 0; s < 2; s++)
        for (int f = 0; f < 64; f++)
            for (int t = 0; t < 64; t++)
                History[s][f][t] /= 2;
    
    // Time Management
    long opt_time = 0;
    long max_time = 0;

    if (movetime != -1) {
        opt_time = (long)(movetime * 0.9);
        max_time = movetime - 20; 
    } else {
        long time_left = (pos->side == WHITE) ? wtime : btime;
        long inc = (pos->side == WHITE) ? winc : binc;

        int move_overhead = 50; 
        time_left -= move_overhead;
        if (time_left < 20) time_left = 20;

        if (movestogo == 0 || movestogo > 40) movestogo = 40; 

        opt_time = (time_left / movestogo) + (inc * 3 / 4);
        max_time = (time_left / 5); 

        if (opt_time >= time_left) opt_time = time_left - 10;
        if (max_time >= time_left) max_time = time_left - 10;
        if (opt_time < 1) opt_time = 1;
        if (max_time < 1) max_time = 1;
    }

    int fixedDepth = (depth != -1);
    StopTime = StartTime + max_time;
    if(depth == -1) depth = MAX_DEPTH;

    StrengthParams params = { MAX_DEPTH, 0ULL, 0, 0.0, 0, 0, -1 };
    if (LimitStrength) {
        params = GetStrengthParams(UciElo);
    }
    
    // --- OPENING BOOK CHECK ---
    if (!LimitStrength || params.maxBookPly < 0 || pos->hisPly < params.maxBookPly) {
        double bookExp = (!LimitStrength || UciElo >= 2200) ? 1.0 : 0.5;
        Move bookMove = GetBookMoveWeighted(pos, bookExp);
        if(bookMove.from != NO_SQ) {
            char *files = "abcdefgh";
            char *ranks = "12345678";
            
            // Message propre pour l'interface
            printf("info string Playing from Book\n");
            
            printf("bestmove %c%c%c%c", files[bookMove.from%8], ranks[bookMove.from/8], files[bookMove.to%8], ranks[bookMove.to/8]);
            if(bookMove.promoted != EMPTY) {
                char pChar = 'q';
                if(bookMove.promoted == N || bookMove.promoted == n) pChar = 'n';
                if(bookMove.promoted == R || bookMove.promoted == r) pChar = 'r';
                if(bookMove.promoted == B || bookMove.promoted == b) pChar = 'b';
                printf("%c", pChar);
            }
            printf("\n");
            return; // Skip search completely!
        }
    }
    // --------------------------

    if (LimitStrength) {
        MaxNodes = params.maxNodes;
        MaxQDepth = params.maxQDepth;
        EvalNoiseAmp = params.evalNoise;
        if (params.pieceJitter > 0) {
            for (int t = 0; t < 5; ++t) {
                ActivePieceJitter[t] = (int)lround(GamePieceJitterSeed[t] * (double)params.pieceJitter);
                if (ActivePieceJitter[t] != 0) {
                    HasActivePieceJitter = 1;
                }
            }
        }
        if (depth > params.maxDepth) {
            depth = params.maxDepth;
        }
    }

    // CORRECTION : Toujours initialiser avec EMPTY (12) et pas 0 (qui est le pion P)
    Move bestMoveSoFar = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};

    if (LimitStrength && params.tempWdl > 0.0) {
        bestMoveSoFar = SearchRootWindowed(pos, depth, opt_time, &params);
    } else if (!LimitStrength && MultiPV > 1) {
        bestMoveSoFar = SearchRootMultiPV(pos, depth, opt_time, MultiPV);
    } else {
    Move pvLine[MAX_DEPTH];
    int isTimedGame = (!fixedDepth && movetime == -1 && MaxNodes == 0);

    // Fast exit on 0 or 1 legal move during timed games
    int effectiveMaxDepth = depth;
    if (isTimedGame) {
        Move rootRaw[MAX_MOVES];
        int rootRawCount = 0;
        GenerateMoves(pos, rootRaw, &rootRawCount);
        int rootLegalCount = 0;
        Move onlyLegal = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
        for (int m = 0; m < rootRawCount; ++m) {
            if (MakeMove(pos, rootRaw[m])) {
                TakeMove(pos, rootRaw[m]);
                onlyLegal = rootRaw[m];
                rootLegalCount++;
                if (rootLegalCount > 1) break;
            }
        }
        if (rootLegalCount == 0) {
            effectiveMaxDepth = 0;
        } else if (rootLegalCount == 1) {
            bestMoveSoFar = onlyLegal;
            effectiveMaxDepth = 1;
        }
    }
    
    int previousScore = 0;
    Move prevBestMove = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
    int bestMoveStability = 0;
    
    for(int d=1; d<=effectiveMaxDepth; ++d) {
        CurrentSearchDepth = d;
        int alpha = -INF;
        int beta = INF;
        int score;
        int delta = 25;

        if (d >= 4) {
            alpha = previousScore - delta;
            beta = previousScore + delta;
        }

        while (1) {
            pvLine[0].from = NO_SQ;
            ResetSearchStack();
            score = Negamax(pos, d, alpha, beta, 0, 0, &SearchStackBuf[4], pvLine);
            if (StopSearch) break;

            if (score <= alpha) {
                beta = (alpha + beta) / 2;
                alpha = score - delta;
                if (alpha < -INF) alpha = -INF;
                delta *= 2;
            } else if (score >= beta) {
                beta = score + delta;
                if (beta > INF) beta = INF;
                delta *= 2;
            } else {
                break;
            }

            if (delta > 500) {
                alpha = -INF;
                beta = INF;
            }
        }
        
        if(StopSearch) break;
        int prevScoreBeforeIter = previousScore;
        previousScore = score;
        
        // FIX: Verify pvLine[0] strictly exists in the legal move list before storing
        if(pvLine[0].from != NO_SQ) {
            Move legals[MAX_MOVES]; int lCount = 0;
            GenerateMoves(pos, legals, &lCount);
            for(int m = 0; m < lCount; ++m) {
                if(legals[m].from == pvLine[0].from && 
                   legals[m].to == pvLine[0].to && 
                   legals[m].promoted == pvLine[0].promoted) {
                    if (MakeMove(pos, legals[m])) {
                        TakeMove(pos, legals[m]);
                        bestMoveSoFar = legals[m];
                    }
                    break;
                }
            }
        }

        if (d > 1 && bestMoveSoFar.from != NO_SQ && SameMove(bestMoveSoFar, prevBestMove)) {
            bestMoveStability++;
        } else {
            bestMoveStability = 0;
        }
        prevBestMove = bestMoveSoFar;
        
        long t = GetTimeMs() - StartTime;
        printf("info depth %d ", d);
        PrintUciScore(score);
        printf(" nodes %llu time %ld pv ", (unsigned long long)Nodes, t);
        
        int i = 0;
        while(pvLine[i].from != NO_SQ && i < MAX_DEPTH) {
             char *files = "abcdefgh";
             char *ranks = "12345678";
             printf("%c%c%c%c", files[pvLine[i].from%8], ranks[pvLine[i].from/8], files[pvLine[i].to%8], ranks[pvLine[i].to/8]);
             if(pvLine[i].promoted != EMPTY) {
                 char pChar = 'q';
                 if(pvLine[i].promoted == N || pvLine[i].promoted == n) pChar = 'n';
                 if(pvLine[i].promoted == R || pvLine[i].promoted == r) pChar = 'r';
                 if(pvLine[i].promoted == B || pvLine[i].promoted == b) pChar = 'b';
                 printf("%c", pChar);
             }
             printf(" ");
             i++;
        }
        printf("\n");
        
        if (MaxNodes > 0 && Nodes >= MaxNodes) break;

        // Dynamic Time Management (Node-TM + PV stability + score-drop extension)
        if (isTimedGame) {
            long targetTime = opt_time;
            if (d >= 5 && bestMoveSoFar.from != NO_SQ) {
                double bestFrac = (Nodes > 0)
                                ? ((double)RootMoveNodes[bestMoveSoFar.from][bestMoveSoFar.to] / (double)Nodes)
                                : 0.5;
                double nodeScale = (1.5 - bestFrac) * 1.35;
                if (nodeScale < 0.55) nodeScale = 0.55;
                if (nodeScale > 1.75) nodeScale = 1.75;

                double stabScale = 1.0;
                if (bestMoveStability == 0) stabScale = 1.20;
                else if (bestMoveStability == 1) stabScale = 1.05;
                else if (bestMoveStability <= 3) stabScale = 0.95;
                else if (bestMoveStability <= 6) stabScale = 0.85;
                else stabScale = 0.78;

                double dropScale = 1.0;
                if (abs(score) < MATE_SCORE - MAX_DEPTH && abs(prevScoreBeforeIter) < MATE_SCORE - MAX_DEPTH) {
                    int scoreDrop = prevScoreBeforeIter - score;
                    if (scoreDrop > 15) {
                        dropScale = 1.0 + ((double)scoreDrop / 120.0);
                        if (dropScale > 1.50) dropScale = 1.50;
                    }
                }

                targetTime = (long)((double)opt_time * nodeScale * stabScale * dropScale);
                if (targetTime < opt_time / 3) targetTime = opt_time / 3;
                if (targetTime > max_time) targetTime = max_time;
            }
            if (t >= targetTime && effectiveMaxDepth > 1) break;
        } else if (movetime != -1) {
            if (t >= opt_time && effectiveMaxDepth > 1) break;
        }
    }
    }
    
    // Bestmove and Fallback Logic Fix
    if(bestMoveSoFar.from != NO_SQ) {
         char *files = "abcdefgh";
         char *ranks = "12345678";
         printf("bestmove %c%c%c%c", files[bestMoveSoFar.from%8], ranks[bestMoveSoFar.from/8], files[bestMoveSoFar.to%8], ranks[bestMoveSoFar.to/8]);
         if(bestMoveSoFar.promoted != EMPTY) {
             char pChar = 'q';
             if(bestMoveSoFar.promoted == N || bestMoveSoFar.promoted == n) pChar = 'n';
             if(bestMoveSoFar.promoted == R || bestMoveSoFar.promoted == r) pChar = 'r';
             if(bestMoveSoFar.promoted == B || bestMoveSoFar.promoted == b) pChar = 'b';
             printf("%c", pChar);
         }
         printf("\n");
    } else {
        Move mList[MAX_MOVES]; int count=0; GenerateMoves(pos, mList, &count);
        int foundLegal = 0;
        for(int i=0; i<count; ++i) {
            if(MakeMove(pos, mList[i])) {
                 TakeMove(pos, mList[i]);
                 char *files = "abcdefgh";
                 char *ranks = "12345678";
                 printf("bestmove %c%c%c%c", files[mList[i].from%8], ranks[mList[i].from/8], files[mList[i].to%8], ranks[mList[i].to/8]);
                 if(mList[i].promoted != EMPTY) {
                     char pChar = 'q';
                     if(mList[i].promoted == N || mList[i].promoted == n) pChar = 'n';
                     if(mList[i].promoted == R || mList[i].promoted == r) pChar = 'r';
                     if(mList[i].promoted == B || mList[i].promoted == b) pChar = 'b';
                     printf("%c", pChar);
                 }
                 printf("\n");
                 foundLegal = 1;
                 break;
            }
        }
        if(!foundLegal) {
            printf("bestmove 0000\n");
        }
    }
}

int IsRepetition(const Board *pos) {
    // Check history, bounded by the 50-move rule
    int limit = pos->hisPly - pos->fiftyMove;
    if(limit < 0) limit = 0;
    for(int i = pos->hisPly - 2; i >= limit; i -= 2) {
        if(pos->historyPosKey[i] == pos->posKey) return 1;
    }
    return 0;
}

// Generates a FEN string from current Board state
void GetBoardFen(const Board *pos, char *fen) {
    int rank, file, emptyCount;
    char *ptr = fen;

    for (rank = 7; rank >= 0; rank--) {
        emptyCount = 0;
        for (file = 0; file < 8; file++) {
            int sq = rank * 8 + file;
            int piece = pos->board[sq];

            if (piece == EMPTY) {
                emptyCount++;
            } else {
                if (emptyCount > 0) {
                    *ptr++ = '0' + emptyCount;
                    emptyCount = 0;
                }
                char pChars[] = "PNBRQKpnbrqk";
                *ptr++ = pChars[piece];
            }
        }
        if (emptyCount > 0) *ptr++ = '0' + emptyCount;
        if (rank > 0) *ptr++ = '/';
    }

    *ptr++ = ' ';
    *ptr++ = (pos->side == WHITE) ? 'w' : 'b';
    *ptr++ = ' ';

    if (pos->castlePerm == 0) {
        *ptr++ = '-';
    } else {
        if (pos->castlePerm & WKCA) *ptr++ = 'K';
        if (pos->castlePerm & WQCA) *ptr++ = 'Q';
        if (pos->castlePerm & BKCA) *ptr++ = 'k';
        if (pos->castlePerm & BQCA) *ptr++ = 'q';
    }

    *ptr++ = ' ';
    if (pos->enPas == NO_SQ) {
        *ptr++ = '-';
    } else {
        *ptr++ = 'a' + (pos->enPas % 8);
        *ptr++ = '1' + (pos->enPas / 8);
    }
    *ptr = '\0';
}

// Runs self-play data generation with Iterative Deepening
void RunDataGen(int numGames, int maxPlies, int searchDepth, const char *outFile) {
    FILE *f = fopen(outFile, "a");
    if (!f) {
        printf("Error: Could not open output file %s\n", outFile);
        return;
    }

    printf("Starting self-play generation: %d games at Depth %d -> File: %s\n", numGames, searchDepth, outFile);

    static Board gPos;
    int savedPersonalityId = ActivePersonalityId;
    const Personality *savedPersonality = ActivePersonality;
    int savedRootSide = RootSide;
    int savedRootMyPhase = RootMyPhase;
    int savedRootEnemyPhase = RootEnemyPhase;
    int savedRootMyQueen = RootMyQueen;
    int savedRootEnemyQueen = RootEnemyQueen;
    int savedRootMyPawns = RootMyPawns;
    ActivePersonalityId = PERS_STANDARD;
    ActivePersonality = &Personalities[PERS_STANDARD];

    StopTime = 0x7FFFFFFFFFFFFFFFLL; // Disable timer cutoff
    MaxNodes = 0;
    MaxQDepth = 0;
    EvalNoiseAmp = 0;
    memset(ActivePieceJitter, 0, sizeof(ActivePieceJitter));
    HasActivePieceJitter = 0;
    CurrentSearchDepth = 0;
    ClearTT(); // Clear TT once before data generation starts

    for (int g = 1; g <= numGames; ++g) {
        // Increment TT age between games instead of zeroing memory every game
        TTAge++;
        if (TTAge == 0) {
            ClearTT();
        }
        memset(KillerMoves, 0, sizeof(KillerMoves));
        memset(History, 0, sizeof(History));
        memset(ContHist, 0, sizeof(ContHist));
        memset(CapHist, 0, sizeof(CapHist));
        memset(PawnCorrHist, 0, sizeof(PawnCorrHist));
        memset(NonPawnCorrHist, 0, sizeof(NonPawnCorrHist));
        memset(ContCorrHist, 0, sizeof(ContCorrHist));

        ParseFen("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", &gPos);

        char gameFens[512][128];
        int gameScores[512];
        int posCount = 0;

        // 1. Opening Diversity: 6 to 10 random half-moves (3 to 5 full moves)
        int randomPlies = 6 + (rand() % 5);
        for (int r = 0; r < randomPlies; ++r) {
            Move mList[MAX_MOVES]; int count = 0;
            GenerateMoves(&gPos, mList, &count);
            Move legal[MAX_MOVES]; int lCount = 0;
            for (int i = 0; i < count; ++i) {
                if (MakeMove(&gPos, mList[i])) {
                    TakeMove(&gPos, mList[i]);
                    legal[lCount++] = mList[i];
                }
            }
            if (lCount == 0) break;
            MakeMove(&gPos, legal[rand() % lCount]);
        }

        // 2. Play game using iterative deepening search
        float gameResult = 0.5f; // Draw default
        int whiteWinStreak = 0;
        int blackWinStreak = 0;
        for (int ply = 0; ply < maxPlies; ++ply) {
            Move pvLine[MAX_DEPTH];
            Move bestMove = {NO_SQ, NO_SQ, EMPTY, EMPTY, 0};
            int score = 0;

            // --- ITERATIVE DEEPENING (Depth 1 to searchDepth) ---
            // Essential for move ordering, TT population, and performance
            if (NNUE_Loaded) {
                EnsureAccumulatorUpdated(&gPos, WHITE);
                EnsureAccumulatorUpdated(&gPos, BLACK);
            }
            Nodes = 0;
            for (int d = 1; d <= searchDepth; ++d) {
                pvLine[0].from = NO_SQ;
                StopSearch = 0;
                gPos.ply = 0;
                ResetSearchStack();
                score = Negamax(&gPos, d, -INF, INF, 1, 0, &SearchStackBuf[4], pvLine);
                if (pvLine[0].from != NO_SQ) {
                    bestMove = pvLine[0];
                }
                if (Nodes >= 5000) break;
            }

            int inCheck = SqAttacked(gPos.king_sq[gPos.side], gPos.side ^ 1, &gPos);

            // Record quiet positions (avoid tactical noise/checks during training)
            if (!inCheck && ply >= 2 && bestMove.from != NO_SQ &&
                bestMove.capture == EMPTY && bestMove.promoted == EMPTY &&
                abs(score) < 3000 && posCount < 500) {
                GetBoardFen(&gPos, gameFens[posCount]);
                // Save score normalized from White's perspective
                gameScores[posCount] = (gPos.side == WHITE) ? score : -score;
                posCount++;
            }

            // Early adjudication
            if (score > MATE_SCORE - 100) { 
                gameResult = (gPos.side == WHITE) ? 1.0f : 0.0f; 
                break; 
            }
            if (score < -MATE_SCORE + 100) { 
                gameResult = (gPos.side == WHITE) ? 0.0f : 1.0f; 
                break; 
            }

            // Win adjudication for decisive non-mate positions
            int whiteScore = (gPos.side == WHITE) ? score : -score;
            if (whiteScore >= 1000) {
                whiteWinStreak++;
                blackWinStreak = 0;
                if (whiteWinStreak >= 4) {
                    gameResult = 1.0f;
                    break;
                }
            } else if (whiteScore <= -1000) {
                blackWinStreak++;
                whiteWinStreak = 0;
                if (blackWinStreak >= 4) {
                    gameResult = 0.0f;
                    break;
                }
            } else {
                whiteWinStreak = 0;
                blackWinStreak = 0;
            }

            // Apply best move found
            if (bestMove.from == NO_SQ || !MakeMove(&gPos, bestMove)) {
                if (inCheck) {
                    gameResult = (gPos.side == WHITE) ? 0.0f : 1.0f;
                }
                break;
            }

            // Fifty-move rule, insufficient material, or 3-fold repetition
            if (IsRepetition(&gPos) || IsInsufficientMaterial(&gPos) || gPos.fiftyMove >= 100) {
                gameResult = 0.5f;
                break;
            }
        }

        // 3. Write positions from this game
        for (int i = 0; i < posCount; ++i) {
            fprintf(f, "%s | %d | %.1f\n", gameFens[i], gameScores[i], gameResult);
        }
        fflush(f);

        if (g % 10 == 0 || g == numGames) {
            printf("Generated %d / %d games (%d positions in file)...\n", g, numGames, posCount);
        }
    }

    fclose(f);
    ActivePersonalityId = savedPersonalityId;
    ActivePersonality = savedPersonality;
    RootSide = savedRootSide;
    RootMyPhase = savedRootMyPhase;
    RootEnemyPhase = savedRootEnemyPhase;
    RootMyQueen = savedRootMyQueen;
    RootEnemyQueen = savedRootEnemyQueen;
    RootMyPawns = savedRootMyPawns;
    if (ActivePersonalityId != PERS_STANDARD) {
        ClearTT();
    }
    printf("Data generation complete! Saved to %s\n", outFile);
}