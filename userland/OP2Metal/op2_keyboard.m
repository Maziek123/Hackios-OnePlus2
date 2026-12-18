/*
 * The keyboard's first layout on a 360-point-wide screen (16 December 2026).
 *
 * +[UIKeyboardLayoutStar keyboardSizeForInputMode:screenTraits:keyboardType:] answers with the size of Apple's built-in
 * layout. iPhones are 320, 375, 390, 414 or 428 points wide; for our 360 UIKit takes the 320 layout and stretches the
 * keys later. Until then the keyboard is 320 wide, its container grows to 360, and the keys' view, already 360, grows
 * by the same 40 points: the key image is centred in it (UIViewContentModeTop) and lands 20 points too far right, with
 * P and the delete key cut off. Pressing 123 lays it out again, correctly.
 * Here the answer is the screen's keyboard width when Apple's is narrower. Phone keyboards only; not split or floating.
 * Never in SpringBoard (the rule in CLAUDE.md), so its own keyboard (Spotlight) keeps the fault. Only programs that load
 * this bundle (that use Metal) get it.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include "op2_keyboard.h"

typedef CGSize (*size_imp)(Class, SEL, id, id, NSInteger);
static size_imp gAppleSize;
static void (*gLog)(const char *);

static CGSize
keyboardSize(Class self, SEL sel, id mode, id traits, NSInteger type)
{
	CGSize s = gAppleSize(self, sel, mode, traits, type);
	static SEL idiom, split, floating, width;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		idiom = sel_registerName("idiom");
		split = sel_registerName("isSplit");
		floating = sel_registerName("isFloating");
		width = sel_registerName("keyboardWidth");
	});
	if (!traits || ((NSInteger (*)(id, SEL))objc_msgSend)(traits, idiom) != 0 ||
	    ((BOOL (*)(id, SEL))objc_msgSend)(traits, split) || ((BOOL (*)(id, SEL))objc_msgSend)(traits, floating)) {
		return s;
	}
	double w = ((double (*)(id, SEL))objc_msgSend)(traits, width);
	if (s.width > 0 && s.height > 0 && w > s.width && w < 2 * s.width) {
		static dispatch_once_t said;
		dispatch_once(&said, ^{
			char l[96];
			snprintf(l, sizeof l, "keyboard: %.0f x %.0f widened to %.0f", s.width, s.height, w);
			if (gLog) gLog(l);
		});
		s.width = w;
	}
	return s;
}

void
op2_keyboard_fix(void (*log)(const char *))
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		Class star = objc_getClass("UIKeyboardLayoutStar"), traits = objc_getClass("UIKBScreenTraits");
		if (!star || !traits || !strcmp(getprogname(), "SpringBoard")) return;
		Method m = class_getClassMethod(star, sel_registerName("keyboardSizeForInputMode:screenTraits:keyboardType:"));
		const char *need[] = { "idiom", "isSplit", "isFloating", "keyboardWidth" };
		for (unsigned i = 0; i < 4; i++) {
			if (!class_getInstanceMethod(traits, sel_registerName(need[i]))) m = NULL;
		}
		gLog = log;
		if (!m) {
			if (log) log("keyboard: UIKit's methods not found, left alone");
			return;
		}
		gAppleSize = (size_imp)method_getImplementation(m);
		method_setImplementation(m, (IMP)keyboardSize);
		if (log) log("keyboard: width correction on");
	});
}
