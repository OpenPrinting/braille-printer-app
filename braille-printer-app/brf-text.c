//
// Native text to BRF conversion for the Braille Printer Application
//
// Licensed under Apache License v2.0.  See the file "LICENSE" for more
// information.
//

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <liblouis/liblouis.h>

#include "brf-printer.h"

// Hardware margin of the generic embosser, as in drv/generic-brf.drv (1cm),
// in 1/100th of mm
#define BRF_HW_MARGIN 1000

// North American Braille ASCII, indexed by the dot pattern (dot 1 = bit 0)
const char brf_ascii[64] =
  " A1B'K2L@CIF/MSP\"E3H9O6R^DJG>NTQ,*5<-U8V.%[$+X!&;:4\\0Z7(_?W]#Y)=";

// liblouis is not thread-safe, and PAPPL runs jobs of different printers
// in parallel
static pthread_mutex_t brf_louis_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct brf_text_s		// Text layout state
{
  pappl_job_t		*job;		// Job
  pappl_device_t	*device;	// Output device
  int			width,		// Text cells per line
			height,		// Text lines per page
			top_margin,	// Blank lines at the top of a page
			left_margin,	// Blank cells at the start of a line
			pagenum_top,	// Page number on the first line?
			pagenum_bottom;	// Page number on the last line?
  int			line,		// Current line on the page
			page;		// Current page number
  bool			ok;		// No write error so far?
} brf_text_t;


//
// 'brf_get_option()' - Get a job option, or the printer default.
//

const char *				// O - Value or `NULL`
brf_get_option(pappl_job_t *job,	// I - Job
               ipp_t       *driver_attrs,// I - Driver attributes
               const char  *name,	// I - Option name
               char        *buffer,	// I - Value buffer
               size_t      bufsize)	// I - Size of value buffer
{
  ipp_attribute_t	*attr;		// Attribute
  char			defname[256];	// "name-default"


  if ((attr = papplJobGetAttribute(job, name)) == NULL)
  {
    snprintf(defname, sizeof(defname), "%s-default", name);
    attr = ippFindAttribute(driver_attrs, defname, IPP_TAG_ZERO);
  }

  if (!attr)
    return (NULL);

  switch (ippGetValueTag(attr))
  {
    case IPP_TAG_INTEGER :
    case IPP_TAG_ENUM :
        snprintf(buffer, bufsize, "%d", ippGetInteger(attr, 0));
        break;
    case IPP_TAG_BOOLEAN :
        snprintf(buffer, bufsize, "%s", ippGetBoolean(attr, 0) ? "True" : "False");
        break;
    default :
        snprintf(buffer, bufsize, "%s", ippGetString(attr, 0, NULL) ? ippGetString(attr, 0, NULL) : "");
        break;
  }

  return (buffer);
}


int					// O - Integer value
brf_get_int(pappl_job_t *job, ipp_t *driver_attrs, const char *name, int defval)
{
  char	buffer[256];			// Value


  if (!brf_get_option(job, driver_attrs, name, buffer, sizeof(buffer)) || !buffer[0])
    return (defval);

  return (atoi(buffer));
}


//
// 'brf_find_table()' - Resolve the "LibLouis" option into a table list.
//

static char *				// O - Table list (free it) or `NULL`
brf_find_table(pappl_job_t *job,	// I - Job
               const char  *value,	// I - Option value
               int         dots)	// I - Text dots (6 or 8)
{
  char		locale[64],		// Locale, e.g. "en_US"
		language[64],		// Language, e.g. "en"
		query[256],		// liblouis metadata query
		*ptr,			// Pointer into locale
		*table;			// Table found
  const char	*lang;			// LANG value
  int		grade = -1;		// Requested grade


  if (strncmp(value, "Locale", 6))
  {
    // Explicit table name, possibly without its extension
    static const char * const exts[] = { "", ".utb", ".ctb", ".tbl" };

    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i ++)
    {
      snprintf(query, sizeof(query), "%s%s", value, exts[i]);
      if (lou_checkTable(query))
        return (strdup(query));
    }

    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unknown liblouis table '%s'.", value);
    return (NULL);
  }

  if (!strncmp(value, "Locale-g", 8))
    grade = atoi(value + 8);

  if ((lang = getenv("LC_ALL")) == NULL || !*lang)
    if ((lang = getenv("LANG")) == NULL)
      lang = "";

  snprintf(locale, sizeof(locale), "%s", lang);
  if ((ptr = strpbrk(locale, ".@")) != NULL)
    *ptr = '\0';
  if (!locale[0] || !strcmp(locale, "C") || !strcmp(locale, "POSIX"))
  {
    papplLogJob(job, PAPPL_LOGLEVEL_WARN, "No locale set, using en_US to pick the braille table.");
    snprintf(locale, sizeof(locale), "en_US");
  }

  snprintf(language, sizeof(language), "%s", locale);
  if ((ptr = strchr(language, '_')) != NULL)
    *ptr = '\0';

  // Prefer the region, then the language alone
  for (int pass = 0; pass < 2; pass ++)
  {
    char region[64];			// Region, e.g. "en-US"

    snprintf(region, sizeof(region), "%s", locale);
    if ((ptr = strchr(region, '_')) != NULL)
      *ptr = '-';

    snprintf(query, sizeof(query), "language:%s%s%s type:literary dots:%d", language, pass == 0 && strchr(locale, '_') ? " region:" : "", pass == 0 && strchr(locale, '_') ? region : "", dots);
    if (grade >= 0)
    {
      size_t len = strlen(query);
      snprintf(query + len, sizeof(query) - len, " grade:%d", grade);
    }

    if ((table = lou_findTable(query)) != NULL)
    {
      papplLogJob(job, PAPPL_LOGLEVEL_DEBUG, "liblouis query '%s' gives table '%s'.", query, table);
      return (table);
    }
  }

  papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "No liblouis table found for locale '%s'.", locale);
  return (NULL);
}


//
// 'brf_write()' - Write bytes to the embosser.
//

static void
brf_write(brf_text_t *t,		// I - Layout state
          const void *data,		// I - Data
          size_t     len)		// I - Length
{
  if (t->ok && len > 0 && papplDeviceWrite(t->device, data, len) < 0)
  {
    papplLogJob(t->job, PAPPL_LOGLEVEL_ERROR, "Unable to send %u bytes to the embosser.", (unsigned)len);
    t->ok = false;
  }
}


//
// 'brf_page_number()' - Write the braille page number line.
//

static void
brf_page_number(brf_text_t *t)		// I - Layout state
{
  char		number[32],		// Number in BRF, e.g. "#AB"
		line[512];		// Output line
  int		len,			// Length of number
		i;			// Looping var


  // Number sign followed by the digits as letters a-j
  number[0] = '#';
  len       = 1 + snprintf(number + 1, sizeof(number) - 1, "%d", t->page);
  for (i = 1; i < len; i ++)
    number[i] = number[i] == '0' ? 'J' : (char)('A' + number[i] - '1');

  if (len > t->width)
    len = t->width;

  memset(line, ' ', sizeof(line));
  memcpy(line + t->left_margin + t->width - len, number, (size_t)len);
  brf_write(t, line, (size_t)(t->left_margin + t->width));
  brf_write(t, "\r\n", 2);
}


//
// 'brf_start_page()' - Start a page if needed.
//

static void
brf_start_page(brf_text_t *t)		// I - Layout state
{
  if (t->line >= 0)
    return;

  t->page ++;
  t->line = 0;

  for (int i = 0; i < t->top_margin; i ++)
    brf_write(t, "\r\n", 2);

  if (t->pagenum_top)
    brf_page_number(t);
}


//
// 'brf_end_page()' - Finish the current page with a form feed.
//

static void
brf_end_page(brf_text_t *t)		// I - Layout state
{
  if (t->line < 0)
    return;

  if (t->pagenum_bottom)
  {
    for (; t->line < t->height; t->line ++)
      brf_write(t, "\r\n", 2);
    brf_page_number(t);
  }

  brf_write(t, "\f", 1);
  papplJobSetImpressionsCompleted(t->job, 1);
  t->line = -1;
}


//
// 'brf_put_line()' - Write one line of braille cells.
//

static void
brf_put_line(brf_text_t     *t,		// I - Layout state
             const widechar *cells,	// I - Dot patterns
             int            count)	// I - Number of cells
{
  char	line[1024];			// Output line
  int	len = 0;			// Length of line


  brf_start_page(t);

  for (int i = 0; i < t->left_margin && len < (int)sizeof(line) - 2; i ++)
    line[len ++] = ' ';
  for (int i = 0; i < count && len < (int)sizeof(line) - 2; i ++)
    line[len ++] = brf_ascii[cells[i] & 63];
  line[len ++] = '\r';
  line[len ++] = '\n';

  brf_write(t, line, (size_t)len);

  if (++ t->line >= t->height)
    brf_end_page(t);
}


//
// 'brf_put_paragraph()' - Translate and wrap one paragraph.
//

static bool				// O - `true` on success
brf_put_paragraph(brf_text_t     *t,	// I - Layout state
                  const char     *table,// I - liblouis table list
                  const widechar *text,	// I - Paragraph text
                  int            textlen)// I - Length of text
{
  widechar	*cells;			// Translated dot patterns
  int		inlen = textlen,	// Input length
		outlen = textlen * 4 + 16,// Output length
		start,			// Start of current line
		end;			// End of current line


  while (textlen > 0 && text[textlen - 1] == ' ')
    textlen --;

  if (textlen == 0)
    return (true);

  if ((cells = calloc((size_t)outlen + 2, sizeof(widechar))) == NULL)
    return (false);

  // Indent the first line of the paragraph by two cells
  cells[0] = cells[1] = 0;
  pthread_mutex_lock(&brf_louis_mutex);
  if (!lou_translateString(table, text, &inlen, cells + 2, &outlen, NULL, NULL, dotsIO))
  {
    pthread_mutex_unlock(&brf_louis_mutex);
    papplLogJob(t->job, PAPPL_LOGLEVEL_ERROR, "liblouis could not translate the text with '%s'.", table);
    free(cells);
    return (false);
  }
  pthread_mutex_unlock(&brf_louis_mutex);

  if (inlen < textlen)
  {
    papplLogJob(t->job, PAPPL_LOGLEVEL_ERROR, "liblouis only translated %d of %d characters.", inlen, textlen);
    free(cells);
    return (false);
  }
  outlen += 2;

  for (int i = 0; i < outlen; i ++)
    cells[i] &= 0xff;			// Keep the dots, drop LOU_DOTS

  while (outlen > 2 && !cells[outlen - 1])
    outlen --;

  for (start = 0; start < outlen;)
  {
    if (outlen - start <= t->width)
    {
      end = outlen;
    }
    else
    {
      // Break at the last blank cell that fits, or cut a long word
      for (end = start + t->width; end > start && cells[end]; end --);
      if (end == start)
        end = start + t->width;
    }

    brf_put_line(t, cells + start, end - start);

    for (start = end; start < outlen && !cells[start]; start ++);
  }

  free(cells);
  return (true);
}


//
// 'brf_text_filter()' - Convert a text/plain job into BRF natively.
//

bool					// O - `true` on success
brf_text_filter(
    pappl_job_t    *job,		// I - Job
    pappl_device_t *device,		// I - Output device
    void           *cbdata)		// I - Callback data (not used)
{
  pappl_printer_t	*printer = papplJobGetPrinter(job);
  ipp_t			*driver_attrs = papplPrinterGetDriverAttributes(printer);
  pappl_pr_options_t	*options = papplJobCreatePrintOptions(job, INT_MAX, false);
  brf_text_t		t;		// Layout state
  char			value[256],	// Option value
			*table = NULL;	// liblouis table list
  int			dot_distance,	// Distance between dots
			cell_distance,	// Distance between cells
			dots,		// 6 or 8 dots
			line_spacing,	// Distance between lines
			bottom_margin,	// Blank lines at the bottom
			right_margin,	// Blank cells at the end of a line
			fd = -1,	// Input file
			copy;		// Current copy
  char			*data = NULL;	// Input text
  size_t		datalen = 0;	// Length of input text
  widechar		*para = NULL;	// Paragraph being collected
  int			paralen = 0;	// Length of paragraph
  bool			ret = false;	// Return value


  (void)cbdata;

  memset(&t, 0, sizeof(t));
  t.job    = job;
  t.device = device;
  t.ok     = true;
  t.line   = -1;

  // Page layout, as computed by cups-braille.sh for the classic driver
  dot_distance = brf_get_int(job, driver_attrs, "TextDotDistance", 250);
  switch (dot_distance)
  {
    case 220 : cell_distance = 310; break;
    case 250 : cell_distance = 350; break;
    case 320 : cell_distance = 525; break;
    default :
        papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unknown text dot distance %d.", dot_distance);
        goto done;
  }
  dots          = brf_get_int(job, driver_attrs, "TextDots", 6) == 8 ? 8 : 6;
  line_spacing  = brf_get_int(job, driver_attrs, "LineSpacing", 500);
  t.top_margin  = brf_get_int(job, driver_attrs, "TopMargin", 2);
  bottom_margin = brf_get_int(job, driver_attrs, "BottomMargin", 2);
  t.left_margin = brf_get_int(job, driver_attrs, "LeftMargin", 2);
  right_margin  = brf_get_int(job, driver_attrs, "RightMargin", 2);

  t.width  = (options->media.size_width - 2 * BRF_HW_MARGIN + cell_distance) / (dot_distance + cell_distance) - t.left_margin - right_margin;
  t.height = (options->media.size_length - 2 * BRF_HW_MARGIN + line_spacing) / (dot_distance * (dots / 2 - 1) + line_spacing) - t.top_margin - bottom_margin;

  if (brf_get_option(job, driver_attrs, "BraillePageNumber", value, sizeof(value)) && strcmp(value, "None"))
  {
    // The page number takes one line at the top or bottom of the page
    if (!strncmp(value, "Top", 3))
      t.pagenum_top = 1;
    else
      t.pagenum_bottom = 1;
    t.height --;
  }

  if (t.width < 1 || t.height < 1 || t.left_margin + t.width > 500)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "The margins leave no room for text (%dx%d cells).", t.width, t.height);
    goto done;
  }

  papplLogJob(job, PAPPL_LOGLEVEL_DEBUG, "Text area is %d cells by %d lines.", t.width, t.height);

  if (!brf_get_option(job, driver_attrs, "LibLouis", value, sizeof(value)) || !value[0])
    snprintf(value, sizeof(value), "Locale");
  pthread_mutex_lock(&brf_louis_mutex);
  table = brf_find_table(job, value, dots);
  pthread_mutex_unlock(&brf_louis_mutex);
  if (!table)
    goto done;

  // Read the document
  if ((fd = open(papplJobGetFilename(job), O_RDONLY)) < 0)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unable to open '%s': %s", papplJobGetFilename(job), strerror(errno));
    goto done;
  }

  for (;;)
  {
    char	*temp;			// New buffer
    ssize_t	bytes;			// Bytes read

    if ((temp = realloc(data, datalen + 65536)) == NULL)
      goto done;
    data = temp;

    if ((bytes = read(fd, data + datalen, 65536)) < 0)
    {
      papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unable to read '%s': %s", papplJobGetFilename(job), strerror(errno));
      goto done;
    }
    else if (bytes == 0)
      break;

    datalen += (size_t)bytes;
  }

  if ((para = calloc(datalen + 1, sizeof(widechar))) == NULL)
    goto done;

  for (copy = 0; copy < options->copies && t.ok; copy ++)
  {
    size_t	pos = 0;		// Position in document
    bool	newline = false;	// Previous character was a newline?

    paralen = 0;
    t.page  = 0;

    while (pos <= datalen && t.ok)
    {
      unsigned	ch;			// Unicode character
      unsigned char *s = (unsigned char *)data + pos;

      if (pos == datalen)
      {
        ch = 0;
        pos ++;
      }
      else if (s[0] < 0x80 || pos + 1 >= datalen)
      {
        ch = s[0];
        pos ++;
      }
      else if ((s[0] & 0xe0) == 0xc0)
      {
        ch = ((s[0] & 0x1fu) << 6) | (s[1] & 0x3fu);
        pos += 2;
      }
      else if ((s[0] & 0xf0) == 0xe0 && pos + 2 < datalen)
      {
        ch = ((s[0] & 0x0fu) << 12) | ((s[1] & 0x3fu) << 6) | (s[2] & 0x3fu);
        pos += 3;
      }
      else if ((s[0] & 0xf8) == 0xf0 && pos + 3 < datalen)
      {
        ch = ((s[0] & 0x07u) << 18) | ((s[1] & 0x3fu) << 12) | ((s[2] & 0x3fu) << 6) | (s[3] & 0x3fu);
        pos += 4;
      }
      else
      {
        ch = '?';
        pos ++;
      }

      if (ch == '\r')
        continue;

      if (ch == 0 || ch == '\f' || (ch == '\n' && newline))
      {
        // End of paragraph (blank line), page or document
        if (!brf_put_paragraph(&t, table, para, paralen))
          goto done;
        paralen = 0;
        newline = false;

        if (ch == '\f' || ch == 0)
          brf_end_page(&t);
        continue;
      }

      if (ch == '\n')
      {
        // Lines of a paragraph are joined and reflowed
        newline = true;
        ch      = ' ';
      }
      else
        newline = false;

      if (ch == '\t' || ch == 0xa0)
        ch = ' ';

      if (ch == ' ' && (paralen == 0 || para[paralen - 1] == ' '))
        continue;

      para[paralen ++] = (widechar)ch;
    }
  }

  if (brf_get_option(job, driver_attrs, "SendFF", value, sizeof(value)) && !strcasecmp(value, "True"))
    brf_write(&t, "\f", 1);
  if (brf_get_option(job, driver_attrs, "SendSUB", value, sizeof(value)) && !strcasecmp(value, "True"))
    brf_write(&t, "\032", 1);

  papplDeviceFlush(device);
  ret = t.ok;

  done:

  if (fd >= 0)
    close(fd);
  free(data);
  free(para);
  free(table);
  papplJobDeletePrintOptions(options);

  return (ret);
}
