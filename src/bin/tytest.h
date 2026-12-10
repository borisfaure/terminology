#ifndef TERMINOLOGY_TYTEST_H_
#define TERMINOLOGY_TYTEST_H_ 1

#if defined(BINARY_TYTEST)
#define evas_object_textgrid_palette_get  test_textgrid_palette_get
void
test_textgrid_palette_get(const Evas_Object *obj,
                          Evas_Textgrid_Palette pal,
                          int idx,
                          int *r,
                          int *g,
                          int *b,
                          int *a);

#define evas_object_textgrid_cellrow_get  tytest_textgrid_cellrow_get
Evas_Textgrid_Cell *
tytest_textgrid_cellrow_get(Evas_Object *obj, int y);

#if defined(HAVE_TEXTGRID_RGB)
#define evas_object_textgrid_truecolor_set  tytest_textgrid_truecolor_set
void
tytest_textgrid_truecolor_set(Evas_Object *obj, Eina_Bool enabled);

#define evas_object_textgrid_truecolor_cellrow_get  tytest_textgrid_truecolor_cellrow_get
Evas_Textgrid_Truecolor *
tytest_textgrid_truecolor_cellrow_get(Evas_Object *obj, int y);
#endif

#define edje_object_color_class_get  tytest_edje_object_color_class_get
Eina_Bool
tytest_edje_object_color_class_get(Evas_Object *termio EINA_UNUSED, const char *key,
                        int *r, int *g, int *b, int *a,
                        int *r1 EINA_UNUSED, int *g1 EINA_UNUSED, int *b1 EINA_UNUSED, int *a1 EINA_UNUSED,
                        int *r2 EINA_UNUSED, int *g2 EINA_UNUSED, int *b2 EINA_UNUSED, int *a2 EINA_UNUSED);
#define edje_object_color_class_set  tytest_edje_object_color_class_set
Eina_Bool
tytest_edje_object_color_class_set(Evas_Object *termio EINA_UNUSED, const char *key,
                                 int r, int g, int b, int a,
                                 int r1 EINA_UNUSED, int g1 EINA_UNUSED, int b1 EINA_UNUSED, int a1 EINA_UNUSED,
                                 int r2 EINA_UNUSED, int g2 EINA_UNUSED, int b2 EINA_UNUSED, int a2 EINA_UNUSED);

#define evas_object_textgrid_update_add  tytest_textgrid_update_add
void
tytest_textgrid_update_add(Evas_Object *obj, int x, int y, int w, int h);
int
tytest_textgrid_updated_cells_take(void);
int
tytest_mouse_move_jobs_take(void);
#endif

#if defined(BINARY_TYTEST) || defined(BINARY_TYFUZZ)
void
tytest_termio_resize(int w, int h);
Eina_Bool
tytest_resize_budget_take(void);
#endif

#if defined(BINARY_TYTEST) || defined(ENABLE_TEST_UI)
void
test_pointer_canvas_xy_get(int *mx,
                           int *my);

void test_set_mouse_pointer(int mx, int my);
#endif
#endif
