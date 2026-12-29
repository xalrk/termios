# Copies of new/ with one thing changed.
for a in sleep 2000 5000; do cp -r new "v-$a"; (cd "v-$a" && python3 ../rig/stream.py "$a"); done
