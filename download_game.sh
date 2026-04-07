#!/bin/bash
# webOS Archive Game Downloader
# Usage: ./download_game.sh <search_term>
#   Searches the webOS App Museum, lets you pick a game, downloads & extracts it.

GAMES_DIR="$HOME/Games/webos/apps"
MUSEUM_URL="https://appcatalog.webosarchive.org"

urlencode() {
    python3 -c "import urllib.parse,sys; print(urllib.parse.quote(sys.argv[1]))" "$1"
}

search="$1"
if [ -z "$search" ]; then
    echo "Usage: $0 <search_term>"
    echo "Example: $0 'Angry Birds'"
    exit 1
fi

mkdir -p "$GAMES_DIR"

# Search the museum catalog
echo "Searching for '$search'..."
encoded_search=$(urlencode "$search")
html=$(curl -s "$MUSEUM_URL/showMuseum.php?search=${encoded_search}&safe=on")

# Extract app IDs and names from results
mapfile -t app_ids < <(echo "$html" | grep -oP "showMuseumDetails\.php\?[^']*app=\K[0-9]+" | awk 'seen[$0]++==0')
mapfile -t app_names < <(echo "$html" | grep -oP "<b><a href='showMuseumDetails\.php\?[^']*'>\K[^<]+" | awk 'seen[$0]++==0')

if [ ${#app_ids[@]} -eq 0 ]; then
    echo "No results found for '$search'"
    exit 1
fi

echo ""
echo "Found ${#app_ids[@]} result(s):"
for i in "${!app_ids[@]}"; do
    name="${app_names[$i]:-Unknown}"
    id="${app_ids[$i]}"
    if [ -d "$GAMES_DIR/$id" ]; then
        echo "  [$((i+1))] $name (ID: $id) [ALREADY DOWNLOADED]"
    else
        echo "  [$((i+1))] $name (ID: $id)"
    fi
done

echo ""
read -p "Pick a number (or 'q' to quit): " choice
if [ "$choice" = "q" ] || [ -z "$choice" ]; then
    exit 0
fi

idx=$((choice - 1))
if [ $idx -lt 0 ] || [ $idx -ge ${#app_ids[@]} ]; then
    echo "Invalid choice"
    exit 1
fi

APP_ID="${app_ids[$idx]}"
APP_NAME="${app_names[$idx]:-app_$APP_ID}"
echo ""
echo "Downloading: $APP_NAME (ID: $APP_ID)"

# Get the detail page to extract the encoded download URI
detail_html=$(curl -s "$MUSEUM_URL/showMuseumDetails.php?search=${encoded_search}&safe=on&app=$APP_ID")

encoded_uri=$(echo "$detail_html" | grep -oP 'data-encoded-uri="\K[^"]+' | head -1)
if [ -z "$encoded_uri" ]; then
    echo "Error: Could not find download link for app $APP_ID"
    exit 1
fi

# URL-encode the encoded_uri for use in the proxy URL
encoded_uri_param=$(urlencode "$encoded_uri")
proxy_url="$MUSEUM_URL/downloadProxy.php?url=${encoded_uri_param}&appid=$APP_ID"

# Get filename from the proxy response headers
filename=$(curl -sI "$proxy_url" | grep -oP 'filename="\K[^"]+')
if [ -z "$filename" ]; then
    filename="app_${APP_ID}.ipk"
fi
echo "Package: $filename"

# Download the IPK
DL_TMPDIR=$(mktemp -d)
echo "Downloading IPK..."
curl -s -o "$DL_TMPDIR/$filename" "$proxy_url"

if [ ! -s "$DL_TMPDIR/$filename" ]; then
    echo "Error: Download failed"
    rm -rf "$DL_TMPDIR"
    exit 1
fi

echo "Downloaded: $(du -h "$DL_TMPDIR/$filename" | cut -f1)"

# Extract the IPK (it's an ar archive containing data.tar.gz)
DEST="$GAMES_DIR/$APP_ID"
mkdir -p "$DEST"
cd "$DL_TMPDIR"

# IPK is an ar archive
ar x "$filename" 2>/dev/null
if [ -f data.tar.gz ]; then
    tar xzf data.tar.gz -C "$DEST"
elif [ -f data.tar.xz ]; then
    tar xJf data.tar.xz -C "$DEST"
elif [ -f data.tar.bz2 ]; then
    tar xjf data.tar.bz2 -C "$DEST"
elif [ -f data.tar ]; then
    tar xf data.tar -C "$DEST"
else
    echo "Warning: Could not find data archive in IPK, extracting raw..."
    cp "$filename" "$DEST/"
fi

rm -rf "$DL_TMPDIR"

# Show what we got
echo ""
echo "Extracted to: $DEST"
echo "Contents:"
find "$DEST" -maxdepth 4 -type f | head -30

# Check for ARM binaries
echo ""
echo "ARM binaries:"
find "$DEST" -type f -exec sh -c 'file "$1" 2>/dev/null | grep -q "ELF.*ARM" && echo "  $1"' _ {} \;

echo ""
echo "Done! Run with: ./run.sh $APP_ID"
