/* The game's models and textures by the names in its files (assets.c). */
#pragma once
#include "cpu.h"

typedef struct NrModel NrModel;

typedef struct NrMat {
    const NrModel *model;
    char name[17];
    char tex[17], pltt[17]; /* the texture and palette bound to it ("" if none) */
    u32 param;              /* its TEXIMAGE_PARAM as bound */
} NrMat;

struct NrModel {
    u32 mdl, sig;           /* guest address of the model and a signature of its header */
    char name[17];
    int nmat;
    NrMat *mats;
    u32 tex0;               /* the texture block with its textures (found when first needed) */
    int tex0_state;         /* 0 not searched, 1 found, 2 none */
    NrModel *next;
};

/* the model at guest address mdl (registered on first sight; NULL outside main RAM) */
const NrModel *nr_model(u32 mdl);
/* the name of the texture a material draws with TEXIMAGE_PARAM param, or NULL */
const char *nr_tex_name(const NrMat *m, u32 param);
/* each model of each model file in main RAM, with the guest address of each material (fn); count */
int nr_find_models(u32 *files, int max);
int nr_each_model_in(const u32 *files, int nfiles, int (*fn)(const NrModel *m, u32 md, int mat));
