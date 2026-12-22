# LibreOffice headless: docx and odt to PDF, csv to xlsx and back
. "$(dirname "$0")/lib2.sh"
printf '# Office\n\nconverted paragraph\n' > d.md
timeout 100 pandoc d.md -o a.docx; timeout 100 pandoc d.md -o b.odt
so() { timeout 400 soffice -env:UserInstallation=file://$D/profile --headless --convert-to "$@"; }
for f in a.docx b.odt; do
  chk convert-${f#*.} so pdf --outdir "$D/${f%.*}" "$f"
  is text-${f#*.} 'Office converted paragraph' sh -c "echo \$(pdftotext ${f%.*}/${f%.*}.pdf - | tr -d '\f' | grep -vx '[0-9]*')"
done
printf 'x,y\n1,2\n3,4\n' > t.csv
chk xlsx so xlsx --outdir "$D/x" t.csv
is csv-back 'x,y 1,2 3,4' sh -c "timeout 400 soffice -env:UserInstallation=file://$D/profile --headless --convert-to csv --outdir y x/t.xlsx >/dev/null 2>&1; echo \$(cat y/t.csv)"
finish
