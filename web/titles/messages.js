"use strict";
// What the messages players leave on each title's server say, the text their
// IDs name, for the |shown| part of their posts.

// Dark Souls II's, from menu/Text/English/BloodMessage*.fmg. A message's data
// is big-endian: at 12 its sentence, 14 a second sentence, 16 its word, 18 a
// second word and 20 the conjunction between them, 0xFF..FF for none.
const DS2_SENTENCES = [
  "{} ahead", "{} required ahead", "Be wary of {}", "Try {}", "Weakness: {}",
  "Visions of {}...", "{}", "{}!", "{}?", "{}...", "Hurrah for {}!",
];
const DS2_CONJUNCTIONS = [
  "and then", "but", "therefore", "in short", "or", "by the way", ", ",
];
const DS2_WORDS = {
  1000: "enemy", 1010: "monster", 1020: "lesser foe", 1030: "tough enemy",
  1040: "boss", 1050: "Hollow", 1060: "skeleton", 1070: "ghost", 1080: "bug",
  1120: "Gyrm", 1130: "beast", 1140: "giant", 1150: "dwarf", 1160: "sniper",
  1170: "caster", 1190: "duo", 1200: "trio", 1210: "saint", 1220: "wretch",
  1230: "charmer", 1240: "poor soul", 1250: "oddball", 1260: "nimble one",
  1270: "laggard", 1280: "moneybags", 1290: "beggar", 1300: "miscreant",
  1310: "liar", 1320: "fatty", 1330: "beanpole", 1340: "merchant",
  1350: "artisan", 1360: "master", 1370: "friend", 1380: "ally",
  1390: "Dark Spirit", 1400: "Phantom", 1410: "Shade", 2000: "bonfire",
  2010: "fog wall", 2030: "lever", 2040: "switch", 2050: "key", 2060: "trap",
  2070: "torch", 2080: "door", 2090: "treasure", 2100: "chest",
  2110: "something", 2120: "quite something", 2130: "weapon", 2140: "shield",
  2150: "projectile", 2160: "armor", 2170: "item", 2180: "ring", 2190: "scroll",
  2200: "ore", 2220: "message", 2230: "bloodstain", 2240: "illusion",
  3000: "close-ranged battle", 3010: "ranged battle",
  3020: "eliminating one at a time", 3030: "luring it out",
  3040: "beating to a pulp", 3050: "ambush", 3060: "pincer attack",
  3070: "hitting them in one swoop", 3080: "dual-wielding", 3090: "stealth",
  3100: "mimicry", 3110: "fleeing", 3120: "charging", 3130: "jumping off",
  3140: "dashing through", 3150: "circling around", 3160: "trapping inside",
  3170: "rescue", 3180: "sorcery", 3190: "pyromancy", 3200: "miracles",
  3210: "hexes", 3220: "pure luck", 3230: "prudence", 3240: "brief respite",
  3250: "play dead", 4000: "jog", 4010: "dash", 4020: "rolling",
  4030: "backstepping", 4040: "jumping", 4050: "attacking", 4060: "jump attack",
  4070: "dash attack", 4080: "counter attack", 4110: "stabbing in the back",
  4120: "guard stun & stab", 4130: "parry stun & stab", 4140: "plunging attack",
  4150: "sweeping attack", 4160: "shield breaking", 4170: "blocking",
  4180: "parrying", 4190: "spell parry", 4200: "locking-on", 4210: "no lock-on",
  4220: "two-handing", 4230: "gesture", 4240: "control", 4250: "destroy",
  5000: "boulder", 5020: "lava", 5050: "poison gas", 5060: "enemy horde",
  5070: "forest", 5080: "cave", 5090: "arena", 5100: "hidden path",
  5110: "detour", 5120: "shortcut", 5130: "dead end", 5140: "labyrinth",
  5160: "hole", 5170: "bright spot", 5180: "dark spot", 5190: "open area",
  5200: "tight spot", 5210: "safe zone", 5220: "danger zone",
  5230: "sniper spot", 5240: "hiding place", 5250: "illusory wall",
  5260: "ladder", 5270: "lift", 5280: "exchange", 5290: "gorgeous view",
  5300: "looking away", 5310: "overconfidence", 5320: "slip-up",
  5330: "oversight", 5340: "fatigue", 5350: "bad luck", 5360: "inattention",
  5370: "loss of stamina", 6000: "front", 6010: "back", 6020: "left",
  6030: "right", 6040: "up", 6050: "down", 6060: "below", 6070: "above",
  6080: "behind", 7000: "head", 7010: "neck", 7020: "stomach", 7030: "back",
  7040: "arm", 7050: "leg", 7060: "rear", 7070: "tail", 7080: "wings",
  7090: "anywhere", 7100: "tongue", 7110: "right arm", 7120: "left arm",
  7130: "right leg", 7140: "left leg", 7150: "right side", 7160: "left side",
  7170: "pincer", 7180: "wheel", 7190: "core", 7200: "horse", 8000: "strike",
  8010: "thrust", 8020: "slash", 8030: "magic", 8040: "sorcery", 8050: "fire",
  8060: "lightning", 8070: "critical hits", 8080: "bleeding", 8090: "poison",
  8100: "toxic", 8110: "curse", 8120: "equipment breakage", 9000: "chance",
  9010: "quagmire", 9020: "hint", 9030: "secret", 9040: "happiness",
  9050: "misfortune", 9060: "life", 9070: "death", 9080: "joy", 9090: "sadness",
  9100: "tears", 9110: "hope", 9120: "despair", 9130: "victory", 9140: "defeat",
  9150: "light", 9160: "dark", 9170: "bravery", 9180: "confidence",
  9190: "vigor", 9200: "revenge", 9210: "resignation", 9220: "overwhelming",
  9230: "regret", 9240: "pointless", 9250: "man", 9260: "woman",
  9270: "recklessness", 9280: "composure", 9290: "guts", 9300: "comfort",
  9310: "silence", 10000: "Good luck", 10010: "Fine work", 10020: "I did it!",
  10030: "I've failed...", 10040: "Here!", 10050: "Not here!",
  10060: "I can't take this...", 10070: "Don't you dare!", 10080: "Do it!",
  10090: "Look carefully", 10100: "Listen carefully", 10110: "Think carefully",
  10120: "This place again?", 10130: "Now the real fight begins",
  10140: "Keep moving", 10150: "Pull back", 10160: "Give it up",
  10170: "Don't give up", 10180: "Help me...", 10190: "Impossible...",
  10200: "Bloody expensive...", 10210: "Nice job",
  10220: "Let me out of here...", 10230: "Stay calm", 10240: "Like a dream...",
  10250: "Are you ready?", 10260: "Praise the Sun!",
};

// What |bytes| of a Dark Souls II message say, null when it isn't one.
function darkSouls2Message(bytes) {
  if (bytes.length !== 24) {
    return null;
  }
  const u16 = (at) => bytes[at] << 8 | bytes[at + 1];
  const part = (sentence, word) => {
    const text = DS2_SENTENCES[sentence];
    return text && text.replace("{}", DS2_WORDS[word] ?? "?");
  };
  const first = part(u16(12), u16(16));
  if (!first) {
    return null;
  }
  const second = part(u16(14), u16(18));
  const conjunction = DS2_CONJUNCTIONS[bytes[20]];
  if (!second || !conjunction) {
    return first;
  }
  return conjunction.startsWith(",") ? `${first}${conjunction}${second}`
                                     : `${first} ${conjunction} ${second}`;
}

// How each title's messages are read.
const MESSAGES = {
  "465307E4": darkSouls2Message,
};
