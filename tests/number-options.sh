#!/bin/bash
#
# Licensed under Apache License v2.0.  See the file "LICENSE" for more
# information.
#
# Print options that must be a number come from the user, and the braille
# filters use them in shell calculations, where bash also runs the commands in
# an array index. Make sure that only numbers get that far.
#
# GHSA-x25x-88vr-xv5g

DIR=$(mktemp -d "${TMPDIR:-/tmp}/number-options.XXXXXX") || exit 99
trap -- 'rm -rf "$DIR"' EXIT

export PPD="$DIR/test.ppd"
cat > "$PPD" <<END
*HWMargins: "28 28 28 28"
*DefaultPageSize: A4
*DefaultTextDotDistance: 250
*DefaultTextDots: 6
*DefaultLineSpacing: 500
*DefaultTopMargin: 2
*DefaultBottomMargin: 2
*DefaultLeftMargin: 2
*DefaultRightMargin: 2
*DefaultGraphicDotDistance: 200
*Defaultpage-left: 15
*Defaultpage-right: 15
*Defaultpage-top: 15
*Defaultpage-bottom: 15
*DefaultEdgeFactor: 1
*DefaultLibLouis: None
*DefaultLibLouis2: None
*DefaultLibLouis3: None
*DefaultLibLouis4: None
END

# Load cups-braille.sh as a filter does, with the given print options
load () {
  rm -f "$MARK"
  OPTIONS="$1" bash -c '. filter/cups-braille.sh
    VALUE=$(getOptionNumber EdgeFactor) || exit 1' > /dev/null 2>&1
}

fail () {
  echo "FAIL: $1"
  touch "$DIR/failed"
}

accept () {
  load "$1" || fail "'$1' was refused"
}

refuse () {
  load "$1" && fail "'$1' was accepted"
  [ ! -e "$MARK" ] || fail "'$1' ran a command"
}

check () {
  export MARK="$DIR/$1"
  accept "$1=8"
  accept "$1=Custom.8"
  for VALUE in '8+x[$(>$MARK)]' 'Custom.8+x[$(>$MARK)]' '8.5+x[$(>$MARK)]' \
	       'x[$(>$MARK)]' $'8\t-negate' 8x -8 1.2.3 .5 .
  do
    refuse "$1=$VALUE"
  done

  case "$1" in
    # These may have a decimal point
    page-*|EdgeFactor) accept "$1=36.5" ;;
    # Empty means that there are no margins
    TopMargin) accept "$1=" ;;
    TextDots) refuse "$1=" ;;
  esac
}

for OPTION in TextDots LineSpacing TopMargin BottomMargin LeftMargin \
	      RightMargin GraphicDotDistance page-left page-right page-top \
	      page-bottom EdgeFactor
do
  check $OPTION &
done
wait

[ ! -e "$DIR/failed" ] || exit 1
echo "PASS: only numbers are accepted"
