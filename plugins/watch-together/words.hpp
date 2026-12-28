#pragma once
// Room names for Watch Together: five words with '-' from this list of 1024
// short words (3 to 5 letters, easy to say, none rude or alike). 50 random bits
// pick the five words (10 bits each), so a name is at most 29 characters.
// Generated from a hand-curated list; keep it sorted, at exactly 1024 entries,
// and without homophones (a room name is read aloud and typed as heard).
// The homophone freedom was checked against the CMU pronouncing dictionary;
// tools/watch_together_sync_test.cpp guards a list of known pairs.

#include <cstdint>
#include <ctime>
#include <string>
#include <sys/random.h>
#include <unistd.h>

namespace watchtogether {

inline constexpr const char* kWords[1024] = {
    "abbey", "acorn", "act", "adder", "adobe", "age", "aid", "aim",
    "air", "alarm", "album", "alder", "alert", "alias", "alive", "alloy",
    "ally", "aloe", "alpha", "altar", "amber", "angle", "anise", "ant",
    "anvil", "ape", "apex", "apple", "apron", "arbor", "arc", "arch",
    "area", "arena", "arm", "army", "aroma", "art", "ash", "aside",
    "ask", "asp", "aspen", "aster", "atlas", "atom", "attic", "audio",
    "avail", "avoid", "awake", "award", "aware", "axe", "axis", "azure",
    "bacon", "badge", "bag", "bagel", "bait", "baker", "ball", "balsa",
    "band", "banjo", "bank", "bar", "bark", "barn", "base", "basil",
    "basin", "bat", "batch", "bath", "baton", "bay", "beach", "bead",
    "beam", "bean", "beard", "beast", "beat", "bed", "bee", "beef",
    "beep", "begin", "bell", "belly", "below", "belt", "bench", "beret",
    "berry", "bevel", "bike", "bill", "bin", "bind", "birch", "bird",
    "birth", "bison", "bit", "blade", "blank", "blaze", "blend", "blimp",
    "blink", "blob", "block", "bloom", "bluff", "blush", "board", "boat",
    "body", "bog", "boil", "bold", "bolt", "bond", "bone", "book",
    "boost", "boot", "booth", "bowl", "box", "brace", "brain", "brand",
    "brass", "brave", "bread", "break", "brick", "brie", "bring", "brisk",
    "broad", "brook", "broom", "brown", "brush", "bud", "bug", "build",
    "bulb", "bulk", "bull", "burst", "bus", "bush", "cabin", "cable",
    "cadet", "cafe", "cage", "cairn", "cake", "calm", "camel", "camp",
    "can", "canal", "candy", "canoe", "cap", "cape", "car", "card",
    "care", "cargo", "carol", "carry", "cart", "carve", "case", "cash",
    "cask", "cast", "cat", "catch", "cater", "cave", "cedar", "cell",
    "cello", "cent", "chain", "chair", "chalk", "champ", "charm", "chart",
    "chasm", "cheek", "chest", "chick", "chili", "chin", "chips", "clam",
    "clamp", "claw", "clean", "clear", "cliff", "clip", "clock", "cloth",
    "cloud", "coach", "coast", "coat", "cobra", "cocoa", "cod", "coil",
    "coin", "comet", "cone", "coral", "cord", "cork", "corn", "couch",
    "cove", "cow", "crab", "crane", "crank", "crate", "cream", "creek",
    "crest", "crisp", "crop", "crow", "crust", "cub", "cube", "cuff",
    "cup", "curl", "curry", "daisy", "date", "deer", "delta", "desk",
    "dial", "dice", "dill", "dip", "dish", "disk", "ditch", "dock",
    "doe", "dog", "doll", "door", "dove", "draft", "drag", "dress",
    "drill", "drink", "drum", "duck", "dune", "dusk", "dust", "eagle",
    "ear", "earth", "eel", "egg", "elbow", "elk", "elm", "ember",
    "emu", "eye", "face", "fan", "fang", "fare", "fence", "fern",
    "ficus", "field", "fig", "file", "finch", "fir", "firm", "fish",
    "fist", "fit", "fjord", "flame", "flask", "flint", "float", "flood",
    "floor", "flora", "flour", "flute", "fog", "foil", "font", "foot",
    "forge", "fork", "fox", "frame", "fresh", "frog", "frost", "fry",
    "fudge", "gate", "gauge", "gear", "gecko", "gift", "glade", "glass",
    "glaze", "glen", "globe", "gloom", "glove", "glow", "glue", "gnat",
    "goat", "gorge", "grain", "gram", "grant", "grape", "graph", "grass",
    "gravy", "green", "grill", "grip", "grove", "grub", "guava", "guide",
    "gulf", "gull", "gum", "gust", "hair", "ham", "hand", "hard",
    "harp", "hash", "hat", "hatch", "hawk", "hay", "hazel", "head",
    "heap", "hedge", "heel", "helm", "hen", "herb", "heron", "hill",
    "hinge", "hint", "hip", "hippo", "hive", "holly", "honey", "hood",
    "hook", "hop", "horn", "horse", "hose", "hosta", "hound", "husky",
    "hyena", "ice", "ink", "inlet", "iron", "isle", "ivy", "jam",
    "jar", "jaw", "jeans", "jelly", "jet", "jewel", "jog", "joint",
    "jug", "juice", "kale", "kayak", "kebab", "keg", "kelp", "key",
    "kilt", "kit", "kiwi", "knee", "knob", "knoll", "knot", "koala",
    "label", "lace", "lake", "lamb", "lamp", "land", "lark", "latch",
    "lava", "lawn", "lazy", "leaf", "lean", "lee", "leek", "leg",
    "lemon", "lemur", "lens", "levee", "lever", "lid", "light", "lilac",
    "lily", "lime", "link", "lint", "lion", "lip", "list", "liver",
    "llama", "load", "loaf", "lock", "log", "loop", "lot", "lotus",
    "lunar", "lung", "lure", "mail", "mango", "map", "maple", "marsh",
    "mash", "mask", "mast", "mat", "match", "maze", "meal", "meat",
    "medal", "melon", "memo", "mesa", "mesh", "meter", "mile", "milk",
    "mill", "mint", "mist", "mitt", "mix", "mocha", "mold", "mole",
    "money", "moon", "moor", "moose", "mop", "moss", "moth", "mount",
    "mouse", "mouth", "mud", "muff", "mug", "mule", "nail", "name",
    "neck", "nerve", "nest", "net", "newt", "niche", "night", "node",
    "noise", "nose", "note", "nut", "oak", "oar", "oasis", "oat",
    "oath", "ocean", "oil", "olive", "onion", "opal", "orbit", "otter",
    "oval", "oven", "owl", "pad", "page", "pail", "paint", "pal",
    "palm", "pan", "panda", "panel", "paper", "park", "part", "pasta",
    "paste", "patch", "path", "pea", "peach", "peak", "pear", "pearl",
    "peat", "pecan", "peg", "pen", "perch", "petal", "phone", "photo",
    "piano", "pick", "pie", "piece", "pig", "pike", "pile", "pin",
    "pinch", "pine", "pipe", "pitch", "pivot", "pizza", "plain", "plan",
    "plank", "plate", "plot", "plug", "plum", "plume", "poem", "pole",
    "pond", "pony", "pool", "poppy", "pork", "port", "pose", "post",
    "pot", "press", "print", "prism", "probe", "prop", "pug", "pulse",
    "pump", "punch", "pup", "pure", "purse", "quail", "quilt", "quote",
    "rack", "radio", "raft", "rail", "rain", "rake", "ram", "ramp",
    "rank", "rat", "raven", "ray", "reed", "reef", "reel", "relay",
    "rent", "rest", "rhino", "rib", "rice", "ridge", "ring", "ripe",
    "river", "road", "rock", "rod", "roll", "roof", "rook", "rope",
    "rose", "round", "row", "ruby", "rug", "rule", "rust", "rye",
    "sack", "safe", "sage", "sail", "salad", "salt", "sand", "satin",
    "sauce", "sauna", "scale", "scarf", "scene", "scope", "score", "scout",
    "scrap", "screw", "sea", "seal", "seat", "seed", "self", "shade",
    "shaft", "shake", "shape", "share", "shark", "sharp", "shave", "shawl",
    "sheen", "sheep", "sheet", "shelf", "shell", "shift", "shin", "shine",
    "ship", "shirt", "shock", "shoe", "shop", "shore", "short", "shove",
    "shred", "shrew", "shrub", "silo", "sink", "siren", "site", "skate",
    "skill", "skin", "skirt", "skull", "skunk", "sky", "slab", "slate",
    "sled", "slide", "sling", "slip", "slope", "slot", "slug", "smile",
    "snack", "snail", "snake", "snap", "snare", "snow", "soap", "sock",
    "soda", "sofa", "soft", "soil", "solar", "solid", "solve", "sonic",
    "sort", "sound", "soup", "sour", "soy", "space", "spade", "span",
    "spark", "speed", "spell", "spend", "spice", "spike", "spill", "spin",
    "spine", "spire", "split", "spoke", "spoon", "sport", "spot", "spray",
    "spur", "squid", "stack", "staff", "stag", "stage", "stair", "stake",
    "stall", "stamp", "stand", "star", "start", "state", "steam", "steel",
    "steep", "steer", "stem", "step", "stick", "stiff", "still", "sting",
    "stoat", "stock", "stone", "stool", "stop", "store", "stork", "storm",
    "stove", "strap", "straw", "strip", "study", "stuff", "stump", "style",
    "sugar", "suit", "sum", "sun", "surf", "surge", "sushi", "swamp",
    "swan", "swap", "swarm", "sweep", "sweet", "swell", "swept", "swift",
    "swing", "syrup", "table", "taco", "tag", "tail", "talk", "tall",
    "tame", "tank", "tap", "tape", "task", "taste", "tax", "tea",
    "teach", "teal", "team", "tear", "tease", "tech", "teeth", "tell",
    "tempo", "tent", "term", "test", "text", "theme", "thick", "thigh",
    "thorn", "three", "throw", "thumb", "tide", "tie", "tiger", "tight",
    "tile", "tilt", "time", "tin", "tint", "tip", "tire", "title",
    "toad", "toast", "toe", "token", "tone", "tool", "tooth", "top",
    "torch", "toss", "total", "touch", "tough", "tour", "towel", "tower",
    "town", "trace", "track", "trade", "trail", "train", "tray", "tread",
    "treat", "tree", "trend", "trial", "tribe", "trim", "trio", "trip",
    "trout", "truck", "trunk", "trust", "tub", "tube", "tulip", "tuna",
    "turf", "turn", "tusk", "tutor", "twig", "twin", "twist", "type",
    "valve", "van", "vapor", "vase", "vault", "veil", "vein", "vent",
    "venue", "verse", "vest", "video", "view", "villa", "vine", "vinyl",
    "viola", "viper", "visor", "vital", "vivid", "vocal", "voice", "vole",
    "volt", "vote", "wade", "wagon", "waist", "wait", "wake", "walk",
    "wall", "waltz", "wand", "warm", "warn", "wash", "wasp", "watch",
    "water", "wave", "wax", "way", "wear", "web", "wedge", "weed",
    "week", "well", "west", "wet", "whale", "wheat", "wheel", "whirl",
    "white", "whole", "wide", "width", "wild", "win", "wind", "wing",
    "wink", "wipe", "wire", "wise", "wish", "wolf", "wood", "wool",
    "word", "work", "world", "worm", "worth", "wrap", "wren", "wrist",
    "write", "yak", "yam", "yard", "yawn", "year", "yell", "young",
    "youth", "zebra", "zero", "zest", "zinc", "zone", "zoo", "zoom",
};

// 50 bits from the operating system; five words joined with '-'.
inline std::string newRoomName() {
    uint64_t bits = 0;
    if (getrandom(&bits, sizeof(bits), 0) != (ssize_t)sizeof(bits)) {
        // Fall back to the monotonic clock and the pid (still not guessable in practice).
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        bits = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 20) ^ ((uint64_t)getpid() << 40);
    }
    std::string name;
    for (int i = 0; i < 5; ++i) {
        if (i) name += '-';
        name += kWords[bits & 1023];
        bits >>= 10;
    }
    return name;
}

// True if every dash-separated part of `text` is a list word (then it can be tidied).
inline bool allListWords(const std::string& text) {
    size_t start = 0;
    for (;;) {
        const size_t dash = text.find('-', start);
        const std::string part = text.substr(start, dash == std::string::npos ? dash : dash - start);
        bool found = false;
        for (const char* w : kWords) {
            if (part == w) { found = true; break; }
        }
        if (!found || part.empty()) return false;
        if (dash == std::string::npos) return true;
        start = dash + 1;
    }
}

}  // namespace watchtogether
