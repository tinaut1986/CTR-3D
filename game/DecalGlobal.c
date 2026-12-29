#include <common.h>

enum
{
	DECAL_NAME_BYTE_COUNT = 0x10,
	DECAL_NAME_WORD_COUNT = DECAL_NAME_BYTE_COUNT / (s32)sizeof(u32),
};

static u32 DecalGlobal_ReadNameWord(const char *name, s32 wordIndex)
{
	u32 word;
	memcpy(&word, &name[wordIndex * (s32)sizeof(word)], sizeof(word));
	return word;
}

static b32 DecalGlobal_NameEquals(const char *lhs, const char *rhs)
{
	return (DecalGlobal_ReadNameWord(lhs, 0) == DecalGlobal_ReadNameWord(rhs, 0)) && (DecalGlobal_ReadNameWord(lhs, 1) == DecalGlobal_ReadNameWord(rhs, 1)) &&
	       (DecalGlobal_ReadNameWord(lhs, 2) == DecalGlobal_ReadNameWord(rhs, 2)) && (DecalGlobal_ReadNameWord(lhs, 3) == DecalGlobal_ReadNameWord(rhs, 3));
}

CTR_STATIC_ASSERT(DECAL_NAME_BYTE_COUNT == 0x10);
CTR_STATIC_ASSERT(DECAL_NAME_WORD_COUNT == 4);
CTR_STATIC_ASSERT(sizeof(((struct Icon *)0)->name) == DECAL_NAME_BYTE_COUNT);
CTR_STATIC_ASSERT(sizeof(((struct IconGroup *)0)->name) == DECAL_NAME_BYTE_COUNT);


// NOTE(aalhendi): ASM-verified NTSC-U 926 0x80022b94-0x80022b9c.
void DecalGlobal_EmptyFunc_MainFrame_ResetDB(void)
{
}


// NOTE(aalhendi): ASM-verified NTSC-U 926 0x80022b9c-0x80022bdc.
void DecalGlobal_Clear(struct GameTracker *gGT)
{
	memset(&gGT->ptrIcons, 0, sizeof(gGT->ptrIcons));
	memset(&gGT->iconGroup, 0, sizeof(gGT->iconGroup));
}

#ifdef CTR_NATIVE
// Text (LOADING..., the FPS readout) is drawn while a level loads, but the pack
// with the font icons is freed at the start and the driver models load over it:
// in a 2P race that left wild icon pointers and crashed the 3DS. The fonts live
// here from then until stage 5 stores the new pack's.
void DecalGlobal_NativeKeepFonts(struct GameTracker *gGT)
{
	enum
	{
		KEEP_ICONS = 0x80
	};
	static struct
	{
		struct IconGroup group;
		struct Icon *ptr[KEEP_ICONS];
		struct Icon icon[KEEP_ICONS];
	} s_kept[FONT_NUM];

	for (int font = 1; font < FONT_NUM; font++)
	{
		const int groupID = data.font_IconGroupID[font];
		struct IconGroup *group = gGT->iconGroup[groupID];
		struct Icon **icons;
		int num;

		// two fonts may share a group, already moved here
		if ((group == NULL) || (((u8 *)group >= (u8 *)s_kept) && ((u8 *)group < (u8 *)(s_kept + FONT_NUM))))
		{
			continue;
		}

		icons = ICONGROUP_GETICONS(group);
		num = (group->numIcons < KEEP_ICONS) ? group->numIcons : KEEP_ICONS;
		s_kept[font].group = *group;
		s_kept[font].group.numIcons = (s16)num;
		for (int i = 0; i < num; i++)
		{
			s_kept[font].ptr[i] = NULL;
			if (icons[i] != NULL)
			{
				s_kept[font].icon[i] = *icons[i];
				s_kept[font].ptr[i] = &s_kept[font].icon[i];
			}
		}
		gGT->iconGroup[groupID] = &s_kept[font].group;
	}
}
#endif


// NOTE(aalhendi): ASM-verified NTSC-U 926 0x80022bdc-0x80022c88.
void DecalGlobal_Store(struct GameTracker *gGT, struct LevTexLookup *LTL)
{
	struct Icon *currIcon;
	struct IconGroup **currGroup;

	if (LTL == 0)
	{
		return;
	}

	for (
	    // array of Icon
	    currIcon = &LTL->firstIcon[0]; currIcon < &LTL->firstIcon[LTL->numIcon]; currIcon++)
	{
		// uint, in case of negatives
		if ((u32)currIcon->global_IconArray_Index < 0x88)
		{
			gGT->ptrIcons[currIcon->global_IconArray_Index] = currIcon;
		}
	}

	for (
	    // array of POINTER to iconGroup
	    currGroup = &LTL->firstIconGroupPtr[0]; currGroup < &LTL->firstIconGroupPtr[LTL->numIconGroup]; currGroup++)
	{
		// use '[0]' to dereference pointer
		if ((u32)currGroup[0]->groupID < 0x11)
		{
			gGT->iconGroup[currGroup[0]->groupID] = currGroup[0];
		}
	}
}


// NOTE(aalhendi): ASM-verified NTSC-U 926 0x80022c88-0x80022d2c.
int *DecalGlobal_FindInLEV(struct Level *level, char *str)
{
	struct LevTexLookup *ltl = level->levTexLookup;

	if (ltl == NULL)
	{
		return NULL;
	}

	struct IconGroup **curr = ltl->firstIconGroupPtr;
	struct IconGroup **end = &ltl->firstIconGroupPtr[ltl->numIconGroup];

	for (; curr < end; curr++)
	{
		struct IconGroup *group = *curr;

		if (DecalGlobal_NameEquals(group->name, str))
		{
			return (int *)group;
		}
	}

	return NULL;
}


// NOTE(aalhendi): ASM-verified NTSC-U 926 0x80022d2c-0x80022db0.
int *DecalGlobal_FindInMPK(u32 *icons, char *str)
{
	struct Icon *icon = (struct Icon *)icons;

	for (; icon->name[0] != '\0'; icon++)
	{
		if (DecalGlobal_NameEquals(icon->name, str))
		{
			return (int *)icon;
		}
	}

	return NULL;
}
