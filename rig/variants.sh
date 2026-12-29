# Copies of new/ with one thing changed.
v() { cp -r new "v-$1"; (cd "v-$1" && sed -i "$3" "$2" && git diff --stat | tail -1); }
v look8 fs/poll.c 's/^            spin_pause();/            for (int j = 0; j < 8; j++) spin_pause();/; s/i < 16; i++/i < 2; i++/'
v look32 fs/poll.c 's/^            spin_pause();/            for (int j = 0; j < 32; j++) spin_pause();/; s/i < 16; i++/i < 1; i++/'
v nolock fs/pipe.c 's/i < 40; i++/i < 0; i++/'
v lock8 fs/pipe.c 's/^        spin_pause();/        for (int j = 0; j < 8; j++) spin_pause();/; s/i < 40; i++/i < 10; i++/'
