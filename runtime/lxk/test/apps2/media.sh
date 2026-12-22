# ffmpeg (encode, decode), ImageMagick, ghostscript, poppler, pandoc
. "$(dirname "$0")/lib2.sh"
ff="ffmpeg -nostdin -v error -y"
chk generate timeout 200 $ff -f lavfi -i testsrc=duration=2:size=320x240:rate=25 -f lavfi -i sine=duration=2 -c:v libx264 -c:a aac -shortest v.mp4
is probe 'h264,320,240 aac' sh -c 'echo $(ffprobe -v error -show_entries stream=codec_name,width,height -of csv=p=0 v.mp4)'
is lossless ok sh -c "timeout 200 $ff -i v.mp4 -map 0:v -f framemd5 a.md5 && timeout 200 $ff -i v.mp4 -an -c:v ffv1 l.mkv && timeout 200 $ff -i l.mkv -f framemd5 b.md5 && [ \$(grep -vc '^#' a.md5) = 50 ] && [ \"\$(grep -v '^#' a.md5 | cut -d, -f6)\" = \"\$(grep -v '^#' b.md5 | cut -d, -f6)\" ] && echo ok"
is webm 'vp9 opus' sh -c "timeout 300 $ff -i v.mp4 -c:v libvpx-vp9 -deadline realtime -c:a libopus o.webm && echo \$(ffprobe -v error -show_entries stream=codec_name -of csv=p=0 o.webm)"
is magick 'PNG 100x50 srgb(255,0,0)' sh -c 'magick -size 200x100 xc:red a.png && magick a.png -resize 50% b.png && magick identify -format "%m %wx%h " b.png && magick b.png -format "%[pixel:p{1,1}]" info:'
is magick-text ok sh -c 'magick -size 300x80 -font DejaVu-Sans -pointsize 30 label:lxtest t.png && [ $(stat -c %s t.png) -gt 500 ] && echo ok'
printf '%%!PS\n/Helvetica findfont 24 scalefont setfont 72 720 moveto (ghost text) show showpage\n' > p.ps
chk ps2pdf timeout 100 gs -q -dNOPAUSE -dBATCH -dSAFER -sDEVICE=pdfwrite -o p.pdf p.ps
is pdftotext 'ghost text' sh -c 'pdftotext p.pdf - | sed -n 1p'
is pdfinfo '1' sh -c 'pdfinfo p.pdf | awk "/^Pages:/ {print \$2}"'
is pdftoppm 'PPM 612x792' sh -c 'pdftoppm -r 72 p.pdf pg && magick identify -format "%m %wx%h" pg-1.ppm'
printf '# Title\n\nsome *words* here.\n' > d.md
is pandoc-html '<h1 id="title">Title</h1>
<p>some <em>words</em> here.</p>' timeout 100 pandoc d.md -t html
is pandoc-docx 'Title some words here.' sh -c 'timeout 100 pandoc d.md -o d.docx && echo $(timeout 100 pandoc d.docx -t plain)'
finish
