Problem Memo – A B Lopez Alvarado, Seth Glasser
GitHub: https://github.com/SethDoj/CS370-Term-Project
## The user
A B wants to keep an orchid but worries about killing it, since orchids are known to be hard to keep alive. Knowing when to water would give them the confidence to keep one.
## The problem
Orchids don't fail on a fixed schedule — they fail when watering doesn't match actual drying conditions. A phalaenopsis in a warm, dry room could dry out in 4 days; the same plant in a humid room could take 10. Calendar watering (the thing almost everyone actually does) either drowns the roots or starves them, and root rot is invisible until the leaves are already yellowing — weeks after the damage was done, and owners end up buying replacement plants at roughly $15–$50 each, depending on size.
## Why a device (the 3 a.m. test)
The rot happens silently, over days, while nobody's watching. Nobody checks their orchid's root zone every morning with a moisture meter — that's the whole reason calendar-watering exists as a coping mechanism. A device that watches continuously and says "don't water yet, still moist, conditions are humid" or "water today, it's dried out fast this week" replaces guesswork with an actual read of the plant's real situation. The device shows its current advice and the reason for it on a status page on the home network, and it works with no internet connection. A phone app can't do this: it has no way to measure how wet the potting mix around the roots is, and it isn't watching at 3 a.m. 
## The sensors (must cooperate, not just coexist)
The capacitive soil moisture probe (read through an ADS1115 ADC) tells us how wet the roots are now. The SHT40's temperature and humidity together give vapor-pressure deficit (VPD), which says how fast the air is pulling water out of the pot. Fitting the soil's drying rate against VPD lets us forecast how many days until the pot is dry. Neither sensor can do that alone, and no single moisture threshold can either, because the same reading means "water tomorrow" in a dry room and "wait four days" in a humid one.
## Mechanisms
E, multi-process architecture: each sensor runs in its own process under a supervisor that restarts anything that crashes or hangs, so one failed sensor costs us that sensor, not the device, and the advice says what data it's missing.

D, crash-consistent storage: the drying forecast needs days of history, so readings go to an append-only log with a checksum on every row; after a power cut we lose at most the row being written, not the history.

## The Risk
Orchids grow in chunky bark, not soil, and cheap capacitive probes read poorly in it. If the probe can't track drying in real orchid media, the forecast has nothing to stand on.
