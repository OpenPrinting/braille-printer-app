//
// Native image embossing for the Braille Printer Application
//
// PAPPL decodes JPEG and PNG images and sends them line by line as 8-bit
// black raster; these callbacks reduce them to a grid of braille dots and
// write them as BRF cells of 2x3 dots.
//
// Licensed under Apache License v2.0.  See the file "LICENSE" for more
// information.
//

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "brf-printer.h"

typedef struct brf_image_s		// Page being embossed
{
  unsigned		width,		// Width in dots (even)
			height,		// Height in dots (multiple of 3)
			xres,		// Raster columns per dot (1/100 of a column)
			yres;		// Raster lines per dot (1/100 of a line)
  unsigned		*sum,		// Sum of darkness per dot
			*count;		// Number of pixels per dot
  bool			negate,		// Negate the image?
			mirror;		// Mirror the image?
  int			edge;		// 0 = none, 1 = outlines
} brf_image_t;


//
// 'brf_image_start_page()' - Prepare the dot grid of a page.
//

bool					// O - `true` on success
brf_image_start_page(
    pappl_job_t        *job,		// I - Job
    pappl_pr_options_t *options,	// I - Job options
    pappl_device_t     *device,		// I - Output device
    unsigned           page)		// I - Page number
{
  ipp_t		*driver_attrs = papplPrinterGetDriverAttributes(papplJobGetPrinter(job));
  brf_image_t	*img;			// Page data
  char		value[256];		// Option value
  int		dot_distance;		// Graphic dot distance in 1/100 mm
  unsigned	page_width,		// Width of the raster in 1/100 mm
		page_height;		// Height of the raster in 1/100 mm


  (void)device;
  (void)page;

  if ((img = calloc(1, sizeof(brf_image_t))) == NULL)
    return (false);

  dot_distance = brf_get_int(job, driver_attrs, "GraphicDotDistance", 200);
  if (dot_distance < 100 || dot_distance > 1000)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unsupported graphic dot distance %d.", dot_distance);
    free(img);
    return (false);
  }

  page_width  = options->header.cupsWidth * 2540 / options->header.HWResolution[0];
  page_height = options->header.cupsHeight * 2540 / options->header.HWResolution[1];

  img->width  = page_width / (unsigned)dot_distance / 2 * 2;
  img->height = page_height / (unsigned)dot_distance / 3 * 3;

  if (img->width < 2 || img->height < 3)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "The page is too small for braille graphics.");
    free(img);
    return (false);
  }

  // Raster pixels per dot, scaled by 100 for integer arithmetic
  img->xres = options->header.cupsWidth * 100 / img->width;
  img->yres = options->header.cupsHeight * 100 / img->height;

  img->sum   = calloc((size_t)img->width * img->height, sizeof(unsigned));
  img->count = calloc((size_t)img->width * img->height, sizeof(unsigned));
  if (!img->sum || !img->count)
  {
    free(img->sum);
    free(img->count);
    free(img);
    return (false);
  }

  img->negate = brf_get_option(job, driver_attrs, "Negate", value, sizeof(value)) && !strcasecmp(value, "True");
  img->mirror = brf_get_option(job, driver_attrs, "mirror", value, sizeof(value)) && !strcasecmp(value, "True");
  img->edge   = !brf_get_option(job, driver_attrs, "Edge", value, sizeof(value)) || strcmp(value, "None");

  papplLogJob(job, PAPPL_LOGLEVEL_DEBUG, "Graphic area is %ux%u dots (%ux%u raster), edge=%d, negate=%d, mirror=%d.", img->width, img->height, options->header.cupsWidth, options->header.cupsHeight, img->edge, img->negate, img->mirror);

  papplJobSetData(job, img);

  return (true);
}


//
// 'brf_image_write_line()' - Add a raster line to the dot grid.
//

bool					// O - `true` on success
brf_image_write_line(
    pappl_job_t         *job,		// I - Job
    pappl_pr_options_t  *options,	// I - Job options
    pappl_device_t      *device,	// I - Output device
    unsigned            y,		// I - Line number
    const unsigned char *line)		// I - Line (8-bit, 255 = black)
{
  brf_image_t	*img = (brf_image_t *)papplJobGetData(job);
  unsigned	dy,			// Dot row
		x;			// Raster column


  (void)device;

  if (!img)
    return (false);

  if ((dy = y * 100 / img->yres) >= img->height)
    return (true);

  for (x = 0; x < options->header.cupsWidth; x ++)
  {
    unsigned dx = x * 100 / img->xres;	// Dot column

    if (dx >= img->width)
      break;

    img->sum[dy * img->width + dx]   += line[x];
    img->count[dy * img->width + dx] ++;
  }

  return (true);
}


//
// 'brf_image_end_page()' - Write the dots of the page as BRF.
//

bool					// O - `true` on success
brf_image_end_page(
    pappl_job_t        *job,		// I - Job
    pappl_pr_options_t *options,	// I - Job options
    pappl_device_t     *device,		// I - Output device
    unsigned           page)		// I - Page number
{
  brf_image_t	*img = (brf_image_t *)papplJobGetData(job);
  unsigned char	*dark,			// Dark dots
		*raised;		// Dots to emboss
  char		*out;			// Output line
  unsigned	x, y, i;		// Looping vars
  bool		ret = true;		// Return value


  (void)options;
  (void)page;

  if (!img)
    return (false);

  dark   = calloc((size_t)img->width * img->height, 1);
  raised = calloc((size_t)img->width * img->height, 1);
  out    = malloc(img->width / 2 + 3);

  if (!dark || !raised || !out)
  {
    ret = false;
    goto done;
  }

  for (i = 0; i < img->width * img->height; i ++)
  {
    bool d = img->count[i] && img->sum[i] / img->count[i] >= 128;

    dark[i] = d != img->negate;
  }

  for (y = 0; y < img->height; y ++)
  {
    for (x = 0; x < img->width; x ++)
    {
      i = y * img->width + x;

      if (!dark[i])
        continue;

      if (img->edge)
      {
        // Keep the outline only: a dark dot next to a light one or the border
        raised[i] = x == 0 || y == 0 || x == img->width - 1 || y == img->height - 1 ||
                    !dark[i - 1] || !dark[i + 1] || !dark[i - img->width] || !dark[i + img->width];
      }
      else
        raised[i] = 1;
    }
  }

  for (y = 0; y < img->height && ret; y += 3)
  {
    unsigned len = 0;			// Length of line

    for (x = 0; x < img->width; x += 2)
    {
      unsigned	sx = img->mirror ? img->width - 2 - x : x;
      unsigned	l = img->mirror ? 1 : 0,// Left and right column of the cell
		r = 1 - l;
      int	cell = 0;		// Dot pattern

      for (unsigned row = 0; row < 3; row ++)
      {
        if (raised[(y + row) * img->width + sx + l])
          cell |= 1 << row;		// Dots 1, 2, 3
        if (raised[(y + row) * img->width + sx + r])
          cell |= 8 << row;		// Dots 4, 5, 6
      }

      out[len ++] = brf_ascii[cell];
    }

    // Trailing blank cells are not needed
    while (len > 0 && out[len - 1] == ' ')
      len --;
    out[len ++] = '\r';
    out[len ++] = '\n';

    if (papplDeviceWrite(device, out, len) < 0)
      ret = false;
  }

  if (ret && papplDeviceWrite(device, "\f", 1) < 0)
    ret = false;

  done:

  free(dark);
  free(raised);
  free(out);
  free(img->sum);
  free(img->count);
  free(img);
  papplJobSetData(job, NULL);

  return (ret);
}
