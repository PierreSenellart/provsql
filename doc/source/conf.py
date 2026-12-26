project = 'ProvSQL'
copyright = '2025, Pierre Senellart'
author = 'Pierre Senellart'

extensions = ['sphinx.ext.todo', 'sphinx.ext.graphviz', 'sphinxcontrib.bibtex', 'sphinx_copybutton', 'sphinx.ext.imgmath', 'sphinx_sitemap', 'sphinxext.opengraph']

# Render math at build time as SVG via LaTeX + dvisvgm rather than
# letting Sphinx's default MathJax handler fetch
# https://cdn.jsdelivr.net/npm/mathjax@3/... at every page load.
# Files go to _images/math/<content-hash>.svg so unchanged formulas
# stay cached across builds (imgmath_embed=True would inline them in
# the HTML, but then there's no on-disk cache and each build re-runs
# LaTeX on every formula -- ~50s for ~136 formulas).  Local relative
# img refs are still zero outgoing requests.
imgmath_image_format = 'svg'
imgmath_use_preview = True
# Match the surrounding prose; the imgmath default (12) and 14 both render
# noticeably smaller than the RTD body text.
imgmath_font_size = 16
# Blackboard-bold digits (the semiring's 0 and 1): amssymb's \mathbb has
# capital letters only, and renders \mathbb{1} as an unrelated glyph.
imgmath_latex_preamble = r'\usepackage{bbm}'

# |cpp| / |cpp17| substitutions: render "C++" and "C++17" as non-breaking
# spans so the browser never wraps between "C+" and the final "+".
rst_prolog = """
.. |cpp| raw:: html

   <span style="white-space: nowrap">C++</span>

.. |cpp17| raw:: html

   <span style="white-space: nowrap">C++17</span>
"""

bibtex_bibfiles = ['../../website/_bibliography/references.bib']
bibtex_default_style = 'pdf_link'
bibtex_reference_style = 'author_year'

# Custom pybtex style: link the title to the PDF when a 'pdf' field is present.
from pybtex.style.formatting.unsrt import Style as UnsrtStyle
from pybtex.style.template import href, field, sentence
from pybtex.plugin import register_plugin

class PDFLinkStyle(UnsrtStyle):
    def format_title(self, e, which_field, as_sentence=True):
        if 'pdf' in e.fields:
            title = href[
                field('pdf', raw=True),
                field(which_field, apply_func=lambda text: text.capitalize())
            ]
            return sentence[title] if as_sentence else title
        return super().format_title(e, which_field, as_sentence)

register_plugin('pybtex.style.formatting', 'pdf_link', PDFLinkStyle)
templates_path = ['_templates']
exclude_patterns = ['_build', 'Thumbs.db', '.DS_Store']

# Canonical URL of the deployed docs: makes Sphinx emit
# <link rel="canonical"> on every page and anchors the sitemap that
# sphinx_sitemap generates (referenced from the website's robots.txt).
html_baseurl = 'https://provsql.org/docs/'
sitemap_url_scheme = '{link}'
sitemap_excludes = ['search.html', 'genindex.html']

# Explicit title: the default is "<project> <release> documentation" and
# the docs are deployed continuously, so a baked-in release would go
# stale (and an empty one yields "ProvSQL  documentation").
html_title = 'ProvSQL documentation'

# Per-page Open Graph tags + <meta name="description"> (auto-extracted
# from each page's first paragraph) for search-engine and social embeds.
ogp_site_url = 'https://provsql.org/docs/'
ogp_site_name = 'ProvSQL documentation'
ogp_image = 'https://provsql.org/docs/_static/logo.png'
ogp_enable_meta_description = True

html_theme = 'sphinx_rtd_theme'
html_theme_options = {
    'style_external_links': True,
    'collapse_navigation': False,
    'style_nav_header_background': '#6B4FA0',
}
html_static_path = ['_static']
html_logo    = '_static/logo.png'
html_favicon = '_static/favicon.ico'
html_css_files = [
    'custom.css',
    # Font Awesome, same release as Studio's index.html: the :fa: role
    # mirrors the icons Studio shows on its buttons and actions.
    'https://use.fontawesome.com/releases/v5.15.4/css/all.css',
]
html_js_files = [
    ('jquery.js', {'priority': 100}),  # sphinx-rtd-theme requires jQuery
    'back-to-site.js',
    'sidebar-toggle.js',  # floating button to collapse the navigation sidebar
    # Shim runs before copybutton.js (default priority 500) and back-fills
    # DOCUMENTATION_OPTIONS.URL_ROOT for sphinx-copybutton 0.4.0 on Sphinx >= 5.
    ('copybutton-shim.js', {'priority': 450}),
]
html_show_sphinx = False
html_show_copyright = False
html_show_sourcelink = False

# ---------------------------------------------------------------------------
# :sqlfunc:`name` role – renders function name as linked monospace code
# pointing to the Doxygen SQL API reference.
# ---------------------------------------------------------------------------

_SQL_FUNC_MAP = {
    'provenance_cmp':           '/doxygen-sql/html/group__semiring__operations.html#ga61cd60009594ebe81df8bb8f44739b44',
    'provenance_cmp_times':     '/doxygen-sql/html/group__semiring__operations.html#ga88e56ed8fbdd4e7e506e388ba8906924',
    'cmp_surviving_factors':    '/doxygen-sql/html/group__semiring__operations.html#ga14e2ecafb7ca244ed577a2df01b3b6be',
    'agg_collapsed_moment':     '/doxygen-sql/html/group__probability.html#ga6ef6a60b91000efb00b326c7f11cd750',
    'agg_collapsed_moments':    '/doxygen-sql/html/group__probability.html#ga504c8402babaae2096dcf17b90b64fbf',
    'agg_row_components':       '/doxygen-sql/html/group__probability.html#ga89260cc350547477f897039418eecbf8',
    'add_provenance':           '/doxygen-sql/html/group__table__management.html#ga00f0d0b04b2b693c974e72aaf095cb3b',
    'migrate_table_info':       '/doxygen-sql/html/group__table__management.html#gad13065fdc8c0b28b7e2c4ae0ba5a4a93',
    'check_store':              '/doxygen-sql/html/group__gate__manipulation.html#ga2a0791e0da60c65cc1427535bd4c0b7e',
    'circuit_cleanup':          '/doxygen-sql/html/group__gate__manipulation.html#ga5cec6e0941e696969ceacc13578bcd6f',
    'replace_input':            '/doxygen-sql/html/group__gate__manipulation.html#ga416b70eb6e5156b435a90a695f3cc564',
    'replace_block':            '/doxygen-sql/html/group__gate__manipulation.html#ga6d35a777166582be4dc651fa43b3520e',
    'probability_is_set':       '/doxygen-sql/html/group__gate__manipulation.html#ga69e8c794196910a756a1415d3cecaa37',
    'replace_update':           '/doxygen-sql/html/group__temporal__db.html#gae7e9ea788102c51a7b7649bfcaa59ec7',
    'transaction_token':        '/doxygen-sql/html/group__update__provenance.html#ga265c74c0b791ad2c1efcc94dc98b0739',
    'stamp_commit_time':        '/doxygen-sql/html/group__update__provenance.html#ga21f7da4c6986a6f43e74ce93368d1df4',
    'substitute_gate':          '/doxygen-sql/html/group__temporal__db.html#gafe08f60a626e80dd1517793a681fcd1c',
    'remove_provenance':        '/doxygen-sql/html/group__table__management.html#ga91ced31ffd25c227390042e5089cb200',
    'provenance':               '/doxygen-sql/html/group__provenance__output.html#ga93c314c9412aff767f5f5f994da091c9',
    'create_provenance_mapping':'/doxygen-sql/html/group__table__management.html#ga3a351113a8b4687b0acc678f7715cf1b',
    'get_gate_type':            '/doxygen-sql/html/group__gate__manipulation.html#ga26773255355efc79f91d3109316bdb8b',
    'get_children':             '/doxygen-sql/html/group__gate__manipulation.html#gad2e6746782ac5b6500ebb8c48f75303b',
    'get_infos':                '/doxygen-sql/html/group__gate__manipulation.html#gae4eb70baaa1d85ecb4bad27cdd6fe708',
    'get_extra':                '/doxygen-sql/html/group__gate__manipulation.html#ga12ce1bcd1609204d091d18d8912b840b',
    'get_nb_gates':             '/doxygen-sql/html/group__gate__manipulation.html#gad694ac39c8517985d39ac6c5fff72d80',
    'identify_token':           '/doxygen-sql/html/group__circuit__introspection.html#gad53f5ec3f9c5d86714dd6299e5a5185e',
    'circuit_subgraph':         '/doxygen-sql/html/group__circuit__introspection.html#ga268dd3b17c88aab9942f9f510a4d36f8',
    'resolve_input':            '/doxygen-sql/html/group__circuit__introspection.html#gace5412596beb2701ce516bbbac62aab2',
    'gate_zero':                '/doxygen-sql/html/group__internal__constants.html#ga13455054a9c6a90a9088d8666b105812',
    'gate_one':                 '/doxygen-sql/html/group__internal__constants.html#ga27aad07a447f5b1f17018ac09ef4ea32',
    'gate_null':                '/doxygen-sql/html/group__internal__constants.html#gab90c762d40201c8ff236e9d04d5abfaa',
    'gate_novalue':             '/doxygen-sql/html/group__internal__constants.html#gacd81d5065efb6b736eeecf896372d977',

    'set_prob':                 '/doxygen-sql/html/group__gate__manipulation.html#ga17334fe1d3969d969eaa18e32a93b4e0',
    'setup_search_path':        '/doxygen-sql/html/namespaceprovsql.html#a98dc558afe958f364b3c13ebe22bc1f7',
    'create_gate':              '/doxygen-sql/html/group__gate__manipulation.html#ga47adb345beee16ad65566b8e2ca96f8a',
    'cond':                     '/doxygen-sql/html/group__gate__manipulation.html#ga1bad4ab2d5313500c908eda06e2e16d3',
    'random_variable_cond':     '/doxygen-sql/html/group__random__variable__type.html#ga95154b86c627e27744fd832fc68020dd',
    'agg_token_cond':           '/doxygen-sql/html/group__agg__token__type.html#gad9a3eecd32a8b0da5b32913b88f31074',
    'given':                    '/doxygen-sql/html/group__gate__manipulation.html#ga8fa072c874c0567dffa60cc220dc7d5b',
    'provenance_not':           '/doxygen-sql/html/group__gate__manipulation.html#ga96b4b52dc83f9cfd8d1bcb9da463b2c1',
    'assume_boolean':           '/doxygen-sql/html/group__gate__manipulation.html#ga354715d39214e595eaaf83e945f76b5d',
    'annotate':                 '/doxygen-sql/html/group__gate__manipulation.html#ga0222676920c50227c6cb304d9fec6057',
    'strip_annotations':        '/doxygen-sql/html/group__gate__manipulation.html#ga095154e790200f09ae6662ec67a68ba1',
    'inversion_free_key':       '/doxygen-sql/html/group__gate__manipulation.html#gabc9bef4d7d0f4147d0f962534b2bedb1',
    'provenance_guard':         '/doxygen-sql/html/group__table__management.html#ga82b3a444b6bd09a949375e1bb6210333',
    'provenance_aggregate':     '/doxygen-sql/html/group__aggregate__provenance.html#ga84525ef02ef6429eda7664e050b83d69',
    'plain':                    '/doxygen-sql/html/group__aggregate__provenance.html#gadd4022a0b0f1e64975b8d1a9613edf17',
    'provenance_semimod':       '/doxygen-sql/html/group__aggregate__provenance.html#ga9a5934a6cee96b33c666d3456d960672',
    'provenance_semimod_nullable': '/doxygen-sql/html/group__aggregate__provenance.html#gafbe959567b7a3d11ef955cc650544a9a',
    'provenance_semimod_skipping': '/doxygen-sql/html/group__aggregate__provenance.html#gaf9fd0d163b6079de23c73049b9b18254',
    'agg_valued_children':      '/doxygen-sql/html/group__aggregate__provenance.html#ga53f86ed43e65ff2d418c47562ff7de80',
    'provenance_times':         '/doxygen-sql/html/group__semiring__operations.html#ga78437a737b6eb9bb21772ec9fb7fcd1d',
    'provenance_assume':        '/doxygen-sql/html/group__gate__manipulation.html#gae31bbf78903ba4280cf212e410f32425',
    'ucq_joint_provenance':     '/doxygen-sql/html/group__probability.html#ga4fb000a5372382935fd480edbf63fe67',
    'ucq_mobius_provenance':    '/doxygen-sql/html/group__probability.html#gac27bc5e7ee53a59ea8da380ea0a5ab92',
    'provenance_plus':          '/doxygen-sql/html/group__semiring__operations.html#ga4f3a411041bc2908f33a0c3a932650b4',
    'get_prob':                 '/doxygen-sql/html/group__gate__manipulation.html#gad8d28be45c1fa36422538d51c7624ce5',
    'probability_evaluate':     '/doxygen-sql/html/group__probability.html#gabffa40fef0e37a75d39d4c39c4a1ec0f',
    'probability':              '/doxygen-sql/html/group__probability.html#gacaedc4a06bc25caeffe79e444fe9926e',
    'probability_bounds':       '/doxygen-sql/html/group__probability.html#gad536a120029130da9a1baddf8fc9b137',
    # Two-terminal network reliability on bounded-treewidth data
    # (columnar internals; the user-facing route is WITH RECURSIVE under
    # provsql.boolean_provenance).
    'provenance_evaluate':      '/doxygen-sql/html/group__semiring__evaluation.html#gab791f6114a92db4517ae7ec45c1e5b62',
    'provenance_evaluate_compiled': '/doxygen-sql/html/group__semiring__evaluation.html#ga825feee88e9c42f94259dcff6f675a8d',
    'choose':                   '/doxygen-sql/html/group__choose__aggregate.html#ga97d3c5ea62acf16a07b53fbb31546b0e',
    'explode_table':            '/doxygen-sql/html/group__choose__aggregate.html#ga7ac922b8e74a757c3ce1006c136145de',
    'shapley':                  '/doxygen-sql/html/group__probability.html#gaa123c9e2955d344d760bf3597dbf2a81',
    'shapley_all_vars':         '/doxygen-sql/html/group__probability.html#ga7e17cfee20ca3b3aa25245a20d47904f',
    'banzhaf':                  '/doxygen-sql/html/group__probability.html#gab6aafaefb4263c72df327525c6918083',
    'banzhaf_all_vars':         '/doxygen-sql/html/group__probability.html#ga661df5e48131390dea4fb75a094e14d0',
    'expected':                 '/doxygen-sql/html/group__probability.html#ga7124b41224adc29ff5405d5ad6db277e',
    'sr_formula':               '/doxygen-sql/html/group__compiled__semirings.html#gae49f63c94b0094be6756f2f42d4caecd',
    'sr_formula_rows':          '/doxygen-sql/html/group__compiled__semirings.html#ga10604bb3ee0b70e69bc217a11008ce66',
    'sr_boolean':               '/doxygen-sql/html/group__compiled__semirings.html#gae51f497a4bfdf9eb41b12f524c85336d',
    'nonzero':                  '/doxygen-sql/html/group__compiled__semirings.html#ga56e444f359bb6eb41c060bde058b7e95',
    'present':                  '/doxygen-sql/html/group__compiled__semirings.html#ga7f46e475d4a8a199db9a366ac1246a2f',
    'sr_boolexpr':              '/doxygen-sql/html/group__compiled__semirings.html#ga41016a3000b008b59848687485b79425',
    'sr_counting':              '/doxygen-sql/html/group__compiled__semirings.html#gad3e2b6c5dc5d0041fc29ee086add1de6',
    'sr_why':                   '/doxygen-sql/html/group__compiled__semirings.html#ga7501c5d75cf9a2920e9176169c310a7f',
    'sr_how':                   '/doxygen-sql/html/group__compiled__semirings.html#gaa4900646bb610cc5159c8dad0b74bb95',
    'sr_which':                 '/doxygen-sql/html/group__compiled__semirings.html#ga86da4e2a0f5c0f865e9e30714748679c',
    'sr_tropical':              '/doxygen-sql/html/group__compiled__semirings.html#ga15fd8726d649d735a5e28289cfce071c',
    'sr_tropical_paths':        '/doxygen-sql/html/group__compiled__semirings.html#gaa662211f18037b355f05fbe2b003c6cb',
    'sr_best_path':             '/doxygen-sql/html/group__compiled__semirings.html#gab5c94ceaa28ab1b24b837de1ab63bb14',
    'sr_regex':                 '/doxygen-sql/html/group__compiled__semirings.html#ga7bd4ea289f9f5cf237fbcaf901ae28e9',
    'sr_viterbi':               '/doxygen-sql/html/group__compiled__semirings.html#ga67d375630a9674bfecd4f87d0d003d31',
    'sr_lukasiewicz':           '/doxygen-sql/html/group__compiled__semirings.html#ga27ff464e570641a7b195ed3578a66ab1',
    'sr_minmax':                '/doxygen-sql/html/group__compiled__semirings.html#ga1861588ff5f551d207f332bccab4626c',
    'sr_maxmin':                '/doxygen-sql/html/group__compiled__semirings.html#gaebd28a3deead5cd455176f19a848e620',
    'sr_subset':                '/doxygen-sql/html/group__compiled__semirings.html#gab973cd80960d35df49da27bf69a1137b',
    'sr_clearance':             '/doxygen-sql/html/group__compiled__semirings.html#gab690e03dd71d1a95c12514319cdf7b6b',
    'visible_at':               '/doxygen-sql/html/group__compiled__semirings.html#gad69d1770f84af45ec9476b430fb24e4d',
    'clearance_settling':       '/doxygen-sql/html/group__compiled__semirings.html#ga53ecac1843b6bc3ccecac3ff0e5cbe28',
    'sr_consent':               '/doxygen-sql/html/group__compiled__semirings.html#ga011ddecbec45c7f5ed71d069878927eb',
    'consented_for':            '/doxygen-sql/html/group__compiled__semirings.html#gaf45d5f0208404beb1ef86f4c7dad89e5',
    'consent_purposes':         '/doxygen-sql/html/group__compiled__semirings.html#gaea0292de8e5309fb31aad30fcce757c7',
    'consent_conflicts':        '/doxygen-sql/html/group__compiled__semirings.html#gaa7b6409ac00b48bdd313936dfe06ff57',
    'sr_temporal':              '/doxygen-sql/html/group__temporal__db.html#ga884ba7ff2679d63ff44b5634e9c5af89',
    'sr_interval_num':          '/doxygen-sql/html/group__temporal__db.html#ga805597c0b6804fa1910834509953154d',
    'sr_interval_int':          '/doxygen-sql/html/group__temporal__db.html#ga3f152bb9594200b9dab03f055dbb2af0',
    'to_provxml':               '/doxygen-sql/html/group__provenance__output.html#gacc9e8b2a47ade6f5c87c27f64b4707b1',
    'view_circuit':             '/doxygen-sql/html/group__provenance__output.html#ga1c6caf1bb91c0cfdfc56c33666d41897',
    'where_provenance':         '/doxygen-sql/html/group__provenance__output.html#ga6ddf85fea18edbd973c118020ff4551b',
    'repair_key':               '/doxygen-sql/html/group__table__management.html#gacfbe67438895e5f153b01bb9352cbc54',
    'undo':                     '/doxygen-sql/html/group__temporal__db.html#ga808c3503353ca13a655e898503acd598',
    'replace_the_circuit':      '/doxygen-sql/html/group__temporal__db.html#gad9d68b2513dd923be53742cb2e6b8021',
    'union_tstzintervals':      '/doxygen-sql/html/group__temporal__db.html#ga28ba21942d023d5fe179b8cb2e0d55be',
    'get_valid_time':           '/doxygen-sql/html/group__temporal__db.html#gab915fa15f7eb16ed4cec41655808359f',
    'timetravel':               '/doxygen-sql/html/group__temporal__db.html#ga6ed389de39a98235f8e0351f2b457134',
    'timeslice':                '/doxygen-sql/html/group__temporal__db.html#gaf77a2208903bcbb2c16754f98000260d',
    'history':                  '/doxygen-sql/html/group__temporal__db.html#gab47b9ac40705c16f21b8babc947c14b7',
    'agg_token_value_text':     '/doxygen-sql/html/group__agg__token__type.html#gadec6242b3b9213ae9dc16c1a15831b03',
    # Continuous-distribution constructors and aggregates
    'normal':                   '/doxygen-sql/html/group__random__variable__type.html#ga6d552e77f21ec2c68563a23357edea38',
    'uniform':                  '/doxygen-sql/html/group__random__variable__type.html#ga55df708ae4e987e2d21e3f376ad628c6',
    'exponential':              '/doxygen-sql/html/group__random__variable__type.html#ga5eaec588a03be28d2924f76013c0b44d',
    'erlang':                   '/doxygen-sql/html/group__random__variable__type.html#gaebceaebb5cdae98469affb8742bb83a9',
    'gamma':                    '/doxygen-sql/html/group__random__variable__type.html#gaf8a69bee158ca60ead6438811578c285',
    'lognormal':                '/doxygen-sql/html/group__random__variable__type.html#ga9309f003803ca50ff223c3056a715e37',
    'logistic':                 '/doxygen-sql/html/group__random__variable__type.html#gaeb8371832472740b9b54b839bb7c3229',
    'weibull':                  '/doxygen-sql/html/group__random__variable__type.html#ga112b5bc05aad7a6b0f6ea9a2008a11e4',
    'binomial':             '/doxygen-sql/html/group__random__variable__type.html#gafe5f45f517197208251219a8ad0b4b1c',
    'categorical_from_log_pmf': '/doxygen-sql/html/group__random__variable__type.html#gaca82e0ff7708f8b9ae3ca28169fa1e48',
    'geometric':            '/doxygen-sql/html/group__random__variable__type.html#ga3b94e9a7e75306f6fa5e12323ade80a0',
    'hypergeometric':       '/doxygen-sql/html/group__random__variable__type.html#ga70dcb0214e31a38ca3c249feefd3a876',
    'negative_binomial':    '/doxygen-sql/html/group__random__variable__type.html#ga0ac6a7bb22bdbf6442242ea7fad3f872',
    'poisson':              '/doxygen-sql/html/group__random__variable__type.html#gafa00971287f2e92695d755a570bf8e28',
    'beta':                     '/doxygen-sql/html/group__random__variable__type.html#ga97964b0d43f920a9fb0fb6874c45fec9',
    'pareto':                   '/doxygen-sql/html/group__random__variable__type.html#gac5e5aafbb11487303c620e0b8be478df',
    'inverse_gamma':            '/doxygen-sql/html/group__random__variable__type.html#ga0d62f60bb65aa75974a9f46020b97f11',
    'inverse_gaussian':         '/doxygen-sql/html/group__random__variable__type.html#gaf1813f43a0d71ca44b296a1e9c6d962b',
    'wald':                     '/doxygen-sql/html/group__random__variable__type.html#gaea782446f0f1f1db5bc7cafdc3ac60ae',
    'chi_squared':              '/doxygen-sql/html/group__random__variable__type.html#ga9e196f226fe68c89dcf5b891c9a9f4ed',
    'rv_families':              '/doxygen-sql/html/group__random__variable__type.html#ga04621b4cf216b7f5ed0bc3ceb8af9700',
    'pow':                      '/doxygen-sql/html/group__random__variable__type.html#gad745e684fb181d804dc9848b988dbe08',
    'power':                    '/doxygen-sql/html/group__random__variable__type.html#gac7a8f335817b3dfdb9e0880774fe5906',
    'ln':                       '/doxygen-sql/html/group__random__variable__type.html#gaeb3c1b8442a6050ee1bc636415d5c0bb',
    'exp':                      '/doxygen-sql/html/group__random__variable__type.html#ga3d80fae2023d03307c2491ee88a9a0bc',
    'sqrt':                     '/doxygen-sql/html/group__random__variable__type.html#ga5d68648d2ca1ee05ea17d6c796abd19d',
    'quantile':                 '/doxygen-sql/html/group__probability.html#ga82ca9fd9531cf491bcefde6850de8321',
    'categorical':              '/doxygen-sql/html/group__random__variable__type.html#ga41d074e6a6e06d585efda49edd32f0a5',
    'mixture':                  '/doxygen-sql/html/group__random__variable__type.html#gabb228422bc96460b22ee9f75c5a4144e',
    'gmm':                      '/doxygen-sql/html/group__random__variable__type.html#ga447dc9a6c975298f7d0dcb7d37a11648',
    'empirical_samples':        '/doxygen-sql/html/group__random__variable__type.html#gad7c2e27e23bf47181b6fde3e84456c0b',
    'empirical_cdf':            '/doxygen-sql/html/group__random__variable__type.html#ga1def7ed4f3d9a3796d6af3fcf210ec40',
    'as_random':                '/doxygen-sql/html/group__random__variable__type.html#ga0826bcc083d15b685e71783a006395f4',
    'sum':                      '/doxygen-sql/html/group__random__variable__type.html#ga833d8a50c45061fdb7f302067a9f0bf1',
    'avg':                      '/doxygen-sql/html/group__random__variable__type.html#ga3e227bce63085af57849b6f021d3992e',
    'product':                  '/doxygen-sql/html/group__random__variable__type.html#ga1e24aafc2de11c41db2f0239feb490de',
    # Polymorphic moment / support dispatchers
    'variance':                 '/doxygen-sql/html/group__probability.html#gab1d52fb442dd262c0ac950d349a87ca3',
    'moment':                   '/doxygen-sql/html/group__probability.html#ga99a2c256122559c1580459699288c20d',
    'central_moment':           '/doxygen-sql/html/group__probability.html#ga738a4694f2c2a43e74414cbbc19739a8',
    'support':                  '/doxygen-sql/html/group__probability.html#ga52dbe84c73d98c50a25784afa173183f',
    'covariance':               '/doxygen-sql/html/group__probability.html#ga3fda2caeb5e9ebcf8f3b9dc5c5fbb41b',
    'correlation':              '/doxygen-sql/html/group__probability.html#gab9108e85a4dbb83b43f606c0abcfa2e8',
    'stddev':                   '/doxygen-sql/html/group__probability.html#ga59286e6cb4c30609fd90e9db82e42c6d',
    # Information-theoretic readouts
    'entropy':                  '/doxygen-sql/html/group__probability.html#ga38e278d379c14574700113af69c4b5f5',
    'kl':                       '/doxygen-sql/html/group__probability.html#ga9addeeb745bd28dca41ff286c36033cc',
    'mutual_information':       '/doxygen-sql/html/group__probability.html#gac3a2e56e6753e67639fb9f43580924f4',
    # min / max order-statistic aggregates over random_variable
    'min':                      '/doxygen-sql/html/group__random__variable__type.html#ga98e3c60a43bba42c3f93f0201ea7e697',
    'max':                      '/doxygen-sql/html/group__random__variable__type.html#gadb004d8a761ea2526dfe1bc31fe942fd',
    # SQL-standard statistic aggregates over random_variable rows
    'covar_pop':                '/doxygen-sql/html/group__random__variable__type.html#ga4feb1f67e46285e9f30df43fd4ef6e80',
    'covar_samp':               '/doxygen-sql/html/group__random__variable__type.html#gac29ea8812e647c91cbc957d7b3f04665',
    'corr':                     '/doxygen-sql/html/group__random__variable__type.html#gac75785665e3f63091097c200a9ef7b3f',
    'stddev_pop':               '/doxygen-sql/html/group__random__variable__type.html#ga48fa5423c7cb473cafc71563fafce37e',
    'stddev_samp':              '/doxygen-sql/html/group__random__variable__type.html#gad15d1502387e11fbf7f4e508c89772bb',
    'percentile_cont':          '/doxygen-sql/html/group__random__variable__type.html#ga42ddf88269d1d4b03c6a0b4be81f7292',
    # Sampling / histogram / simplifier introspection
    'rv_histogram':             '/doxygen-sql/html/group__circuit__introspection.html#ga4e287ff30a597e203f43c80d12098c89',
    'rv_sample':                '/doxygen-sql/html/group__circuit__introspection.html#gaec7d70d0f94f8225861e3377682ce348',
    'and_agg':                  '/doxygen-sql/html/group__random__variable__type.html#ga92aa95852d53bcb64d905bb25db11b0d',
    'evidence':                 '/doxygen-sql/html/group__random__variable__type.html#ga58b0fdca589baadd656773631f7c25e1',
    'observe':                  '/doxygen-sql/html/group__random__variable__type.html#ga909d5429f74a962262eb790c0ed6c06b',
    'shapley_observe':          '/doxygen-sql/html/group__random__variable__type.html#ga458e8ee340827c6fe07c6aa77199ea54',
    'rv_analytical_curves':     '/doxygen-sql/html/group__circuit__introspection.html#ga927310c0e7a80b6b092149b66d679ffb',
    'simplified_circuit_subgraph': '/doxygen-sql/html/group__circuit__introspection.html#ga7717079ec6b1f50ecb1a5a9fd5b15531',
    # Knowledge-compilation pipeline surface
    'tseytin_cnf':              '/doxygen-sql/html/group__provenance__output.html#gac9adb507a155fd2ab9a7e9a4e8cefefd',
    'tseytin_cnf_mapping':      '/doxygen-sql/html/group__provenance__output.html#ga4f9b4ca3dd1a99c8cfb300166cb628a8',
    'compile_to_ddnnf_dot':     '/doxygen-sql/html/group__provenance__output.html#ga867eeefc907a992781979db997501ecb',
    'compile_to_ddnnf':         '/doxygen-sql/html/group__provenance__output.html#gaca26373346a0fc0a821b61a9589cada4',
    'ddnnf_stats':              '/doxygen-sql/html/group__provenance__output.html#gadbc6c13ecd968c3a24906e40c8e0e707',
    'register_tool':            '/doxygen-sql/html/group__provenance__output.html#ga029f6c6fe1da2115ef059ff37581aeb4',
    'unregister_tool':          '/doxygen-sql/html/group__provenance__output.html#ga95d76e5745f90ae4eed4ec350dca5ff3',
    'set_tool_enabled':         '/doxygen-sql/html/group__provenance__output.html#ga64d2d1cecb8ea3dfbb24cad224c8c017',
    'set_tool_preference':      '/doxygen-sql/html/group__provenance__output.html#ga8dc5a0956b0f64ae75a74130a73075f9',
    'tree_decomposition_dot':   '/doxygen-sql/html/group__provenance__output.html#gafecf32e35b73af9cc4070973bcd98ead',
    'tool_available':           '/doxygen-sql/html/group__provenance__output.html#ga4ae4f9f7a08be9333e78028fe10bd6cc',
    # Per-table provenance metadata + base-ancestor registry
    'set_ancestors':            '/doxygen-sql/html/group__table__management.html#ga003841a8da4d0184f7f0bc885fb6418b',
    'remove_ancestors':         '/doxygen-sql/html/group__table__management.html#gae0acb81b52c0cf93e32e62841955ab16',
    'get_ancestors':            '/doxygen-sql/html/group__table__management.html#ga73b67254f1e76d209a5c0be90a328b10',
}


# ---------------------------------------------------------------------------
# :cfunc:`name` role – renders function name as linked monospace code
# pointing to the Doxygen C/C++ API reference.
# ---------------------------------------------------------------------------

_C_FUNC_MAP = {
    # InformationTheory.h / .cpp – entropy / KL / mutual information
    'computeEntropy':            '/doxygen-c/html/namespaceprovsql.html#a8d3113d6bfa7899db5c86e8b543bdcdf',
    'computeKL':                 '/doxygen-c/html/namespaceprovsql.html#a04b05a6694ff75c61665f3b6fc3c6a60',
    'computeMutualInformation':  '/doxygen-c/html/namespaceprovsql.html#a99e27749d5ba6c395fb62152fb024c4d',
    # CollapsedAggMoment.h / .cpp – Rao-Blackwellised aggregate moments
    'aggCollapsedRawMoment':     '/doxygen-c/html/namespaceprovsql.html#a5018112ae0f2df74e7c42cc3b93e6702',
    'collapsedConditionalMoment':'/doxygen-c/html/namespaceprovsql.html#ab95fd12f72331ec04164fe8a9c5869a6',
    # provsql.c – planner hook and query rewriting
    'having_entails_group_existence':
                                 '/doxygen-c/html/provsql_8c.html#a57440d8b9adc042575734ad9b506eaa2',
    '_PG_init':                  '/doxygen-c/html/provsql_8c.html#a29e1a0b0688ac19dbde93824e4ae1a59',
    '_PG_fini':                  '/doxygen-c/html/provsql_8c.html#a7192e52d759211f57ad66638304ea072',
    'provsql_planner':           '/doxygen-c/html/provsql_8c.html#ae30fe6bc52afa5291cd97f93a10f439b',
    'process_query':             '/doxygen-c/html/provsql_8c.html#a93b94031899269cea3d99f82fc7f2bda',
    'has_provenance':            '/doxygen-c/html/provsql_8c.html#af9a93235f73a9ae63ab01cf094d30372',
    'get_provenance_attributes': '/doxygen-c/html/provsql_8c.html#a84ea91c1664bbb8533394fc6da46651c',
    'make_provenance_expression':'/doxygen-c/html/provsql_8c.html#acf5596866c308cc3e125eafce39895ed',
    'make_aggregation_expression': '/doxygen-c/html/provsql_8c.html#a1b1c109be0ffccebf95850749e76ec27',
    'make_row_semimod':          '/doxygen-c/html/provsql_8c.html#ad30864f605060aa66c818d5e91dcd6ec',
    'make_window_aggregation_expression': '/doxygen-c/html/provsql_8c.html#ac0b164f039481c7a9f563844a2afb976',
    'replace_window_aggregations': '/doxygen-c/html/provsql_8c.html#aa1bc0f5d6d296397767c73a7f8a495b4',
    'window_frame_by_values':    '/doxygen-c/html/provsql_8c.html#aef3e15251f6a0dbb10ea38071a337c6c',
    'window_frame_has_current_row': '/doxygen-c/html/provsql_8c.html#a6852877d9ac05e9fd3e8a6b5321dd1fa',
    'plain_row_token':           '/doxygen-c/html/provsql_8c.html#a7c9fc49b4711964f7b15d902c1d8af8f',
    'aggref_over_all_rows':      '/doxygen-c/html/provsql_8c.html#ad946eac88e2b6172f31a7d9284e61f13',
    'make_rank_window':          '/doxygen-c/html/provsql_8c.html#a4b3e756d46c0d1bf0746de1823bc0dd2',
    'make_rank_expression':      '/doxygen-c/html/provsql_8c.html#ac2f0e34f29caf3617ede15c4d20a01cd',
    'make_dense_rank_expression': '/doxygen-c/html/provsql_8c.html#a12766b7a9bda7be4398f8f79aabc0cd6',
    'limit_lowerable':           '/doxygen-c/html/provsql_8c.html#ad55a684189c1ea1509370b61dd1e1caa',
    'lower_limit_to_rank':       '/doxygen-c/html/provsql_8c.html#ab3419922cfdf1e6725e45742b5587c8d',
    'nested_limit_on_provenance': '/doxygen-c/html/provsql_8c.html#ae809e216d546f3bb0ad46e0c6d5e3fb9',
    'make_rv_aggregate_expression': '/doxygen-c/html/provsql_8c.html#af7a0a8db39aef1739545bfe674bba925',
    'nest_set_operations': '/doxygen-c/html/provsql_8c.html#ab773d38514b362f9f40f3bd8eb606b92',
    'having_possible': '/doxygen-c/html/provsql_8c.html#a581f9dedf58964f64ee31a70d360ac99',
    'refuse_except_all': '/doxygen-c/html/provsql_8c.html#a30b3ce1a261ed496bdafbd8e398b68d1',
    'aggregate_keeps_nulls': '/doxygen-c/html/provsql_8c.html#aafc5b86c5150968b06f2b541a5697de0',
    'try_push_into_aggref': '/doxygen-c/html/provsql_8c.html#a9bbb05180c15e0233e8613d103e9141f',
    'add_to_select':             '/doxygen-c/html/provsql_8c.html#a6fe52ea4c7f2cc8eb924135ebf239d85',
    'replace_provenance_function_by_expression': '/doxygen-c/html/provsql_8c.html#a86688dd4394298a3a74a1ef2bd3d69ae',
    'process_insert_select':     '/doxygen-c/html/provsql_8c.html#ac3ee0aa66fe553ba28a2bb2959a440ad',
    'rewrite_dml_rv_surface':    '/doxygen-c/html/provsql_8c.html#a6cb9e0a80453bee2265b6651b85f14f3',
    'restore_insert_source_types': '/doxygen-c/html/provsql_8c.html#a336bd1d4e5e2346acbbd06a6f78845be',
    'inline_ctes':               '/doxygen-c/html/provsql_8c.html#ad7757d9d226dfe9f92af6a032d286241',
    'remove_provenance_attributes_select': '/doxygen-c/html/provsql_8c.html#ab49a6e80331db4c440e34e0b2ec77f14',
    'rewrite_non_all_into_external_group_by': '/doxygen-c/html/provsql_8c.html#aa6aa776cd1d015ffcc6aa21c8b2d2198',
    'process_set_operation_union':'/doxygen-c/html/provsql_8c.html#a61a2f1f0094bc8b60010673f568f16e7',
    'transform_except_into_join':'/doxygen-c/html/provsql_8c.html#a0fdbe2fb23cbd18fb9bcc873dc9e888c',
    'rewrite_agg_distinct':      '/doxygen-c/html/provsql_8c.html#a94b33c910ea1c3ceac4a2e32e79328f9',
    'transform_distinct_into_group_by': '/doxygen-c/html/provsql_8c.html#a00905dfe8e8acbfb740bafab0c5f366b',
    'build_column_map':          '/doxygen-c/html/provsql_8c.html#acf66b583d7d5c92186c17e172ab34edf',
    'replace_aggregations_by_provenance_aggregate': '/doxygen-c/html/provsql_8c.html#a64dcbec21c99e399191a997b19da111c',
    'migrate_probabilistic_quals': '/doxygen-c/html/provsql_8c.html#a807c78bed512a1e85cfd8da28a75078e',
    'normalize_bool_agg_having':   '/doxygen-c/html/provsql_8c.html#a2052985298a365c613a97000258920df',
    'normalize_inner_joins':       '/doxygen-c/html/provsql_8c.html#a10df1e54af32bc885820a2c4fb41d3f1',
    'rows_are_products_of_distinct_inputs': '/doxygen-c/html/provsql_8c.html#af1487e59da977e955ba43589293d0e70',
    'lower_outer_joins':           '/doxygen-c/html/provsql_8c.html#abc3dba035da6be115630d6d785ff5312',
    'process_inert_fetches':       '/doxygen-c/html/provsql_8c.html#ae65ccb57ae31650530372f9529ecb579',
    'rewrite_cond_predicates':     '/doxygen-c/html/provsql_8c.html#a89f14c4a67b4aeb8c1f5361065f7d895',
    'rewrite_probability_events':  '/doxygen-c/html/provsql_8c.html#a3bd18451bf6dc42279bf256d14d64229',
    'normalize_distinct_into_group_by': '/doxygen-c/html/provsql_8c.html#ac200b7613958d5eb50dc38bad6bb297d',
    'MethodCatalog':               '/doxygen-c/html/classprovsql_1_1MethodCatalog.html',
    'MethodCatalog::registerMethod': '/doxygen-c/html/classprovsql_1_1MethodCatalog.html#aa7671ed28fd09070a78978625d0ede79',
    'ProbabilityMethod':           '/doxygen-c/html/classprovsql_1_1ProbabilityMethod.html',
    'createGenericCircuit':        '/doxygen-c/html/classMMappedCircuit.html#af708d32350a7db0c5695cd3efced74e3',
    'insert_agg_token_casts':    '/doxygen-c/html/provsql_8c.html#a539df516de849eb54876a4f98a748861',
    'rewrite_agg_cases':         '/doxygen-c/html/provsql_8c.html#acb952a34bae5cdcdc6287f5ac375c06a',
    'cast_agg_token_mutator':    '/doxygen-c/html/provsql_8c.html#a8b46060e30212f0f364e4a5b0eb00057',
    'try_swap_agg_arith':        '/doxygen-c/html/provsql_8c.html#af775550517655eb2627a685489740061',
    'having_Expr_to_provenance_cmp': '/doxygen-c/html/provsql_8c.html#a0cfaf66fa75b9265bf267b446ac6946f',
    'needs_having_lift':         '/doxygen-c/html/provsql_8c.html#ad70fe33958c5308511eaa33071db07ec',
    'add_eq_from_Quals_to_Expr': '/doxygen-c/html/provsql_8c.html#aa5f16ef0c73e1c7d651b02311994605d',
    'add_eq_from_OpExpr_to_Expr':'/doxygen-c/html/provsql_8c.html#abed26c95056d10b1f670bd37d840d989',
    # provsql.c -- ProcessUtility hook (CTAS / SELECT INTO / matview lineage)
    'provsql_ProcessUtility':       '/doxygen-c/html/provsql_8c.html#ae56f056ce930ff8b74eb514f5ec06780',
    # classify_query.c -- query-time TID/BID/OPAQUE classifier
    'provsql_classify_query':       '/doxygen-c/html/classify__query_8h.html#aafc42e9a94c5f918f87e000a971edcf1',
    'provsql_classify_emit_notice': '/doxygen-c/html/classify__query_8h.html#a66b72aec3f370db5f259ccd410c09118',
    'classify_fromlist_shape_ok':   '/doxygen-c/html/classify__query_8c.html#aaab88d2968bf006992c370d037cc4c29',
    'join_repeats_no_tracked_row':  '/doxygen-c/html/classify__query_8c.html#aa16248bbf18d08d441542b22940524c8',
    'bid_block_key_preserved':      '/doxygen-c/html/classify__query_8c.html#a664d6fcc2b9196bdc7e3943742d0fd68',
    'try_classify_multi_source_tid':'/doxygen-c/html/classify__query_8c.html#a4808d385dcf66ea8cdec978fe1fa4b20',
    'try_classify_union_all':       '/doxygen-c/html/classify__query_8c.html#a6ba0079e029e4bde3631a21d4bb07c87',
    'resolve_through_group_rte':    '/doxygen-c/html/classify__query_8c.html#a8eee1d3eb92521c4c5695f06f8e6dab3',
    # safe_query.c -- safe-query rewriter + propagation pre-passes
    'is_safe_query_candidate':      '/doxygen-c/html/safe__query_8c.html#a91df2747fa3cd9564c35997e464375c1',
    'find_hierarchical_root_atoms': '/doxygen-c/html/safe__query_8c.html#a5bcf3bf32fe73c5efe394d3905863dd9',
    # safe_query.c / provsql.c / probability_evaluate.cpp -- inversion-free path
    'detect_inversion_free':        '/doxygen-c/html/safe__query_8c.html#aca9d89ad57555f7370ff4ed6b2da3156',
    'inversion_free_analyze':       '/doxygen-c/html/safe__query_8c.html#a342698a5b46904bde9771c113dc7721e',
    'build_inversion_free_marker':  '/doxygen-c/html/provsql_8c.html#a879a9faa9dfff10058519146779b9b81',
    'build_inversion_free_ctx':     '/doxygen-c/html/provsql_8c.html#a64938014e4b430635dded08a3aaa04cf',
    'build_inversion_free_union_ctx': '/doxygen-c/html/provsql_8c.html#ac029a03ba8cae2fb3621562b3ab7b0d6',
    'flatten_spj_subqueries':       '/doxygen-c/html/provsql_8c.html#a608a128b6f1163d24084d84921ae17b9',
    'collect_inversion_free_keys':  '/doxygen-c/html/probability__evaluate_8cpp.html#ad6aecf20efa24056c8aaa8916f0aa0cf',
    'inversion_free_rank':          '/doxygen-c/html/probability__evaluate_8cpp.html#a4af7498c19280bf9922d972376add212',
    # safe_query_cert.h / StructuredDNNF.h -- inversion-free certificate + builder types
    'SafeCert':                     '/doxygen-c/html/structSafeCert.html',
    'SafeCertKey':                  '/doxygen-c/html/structSafeCertKey.html',
    'InvFreeMarkerCtx':             '/doxygen-c/html/structInvFreeMarkerCtx.html',
    'StructuredDNNFBuilder':        '/doxygen-c/html/classStructuredDNNFBuilder.html',
    'InputKey':                     '/doxygen-c/html/structStructuredDNNFBuilder_1_1InputKey.html',
    # provsql_utils.c -- per-backend caches
    'provsql_lookup_table_info':    '/doxygen-c/html/provsql__utils_8c.html#a5c4d2df8376ef2146c9fd66b41209ee2',
    'provsql_lookup_ancestry':      '/doxygen-c/html/provsql__utils_8c.html#a38251c2fff675bfffeef4317ae3e4a84',
    # MMappedCircuit class members
    'MMappedCircuit::createGate':       '/doxygen-c/html/classMMappedCircuit.html#a2f5cad49671227a1893e5a99b1987e7f',
    # Per-relation metadata struct
    'ProvenanceTableInfo':          '/doxygen-c/html/structProvenanceTableInfo.html',
    # provsql_utils.h – OID cache
    'constants_t':               '/doxygen-c/html/structconstants__t.html',
    'get_constants':             '/doxygen-c/html/provsql__utils_8h.html#a75e7d48321cea0156f8ad4c039c877a0',
    # provsql_mmap – background worker
    'RegisterProvSQLMMapWorker': '/doxygen-c/html/provsql__mmap_8c.html#af31c1c517f22a6923f390b75d36506be',
    'provsql_internal_create_gate': '/doxygen-c/html/provsql__mmap_8c.html#a0c6ecef787adeb0669e6678e28dbe0d5',
    'provsql_internal_create_gate_with': '/doxygen-c/html/provsql__mmap_8c.html#a28abb32034f13d8023ea77861db40030',
    'provsql_worker_read':       '/doxygen-c/html/provsql__mmap_8c.html#aa0e8ab67fd51fbd527d91c715572cf45',
    'provsql_store_close':       '/doxygen-c/html/provsql__mmap_8c.html#a188db3ad1e38f90759113f95a7dae893',
    'provsql_mmap_worker':       '/doxygen-c/html/provsql__mmap_8h.html#a3f084145f583f08b2532c36a79925697',
    'initialize_provsql_mmap':   '/doxygen-c/html/MMappedCircuit_8cpp.html#aa0bba27d6f73596ef0972bb0541cc244',
    'provsql_mmap_main_loop':    '/doxygen-c/html/MMappedCircuit_8cpp.html#a9215628e0312d309db481dbd27c8dabe',
    'destroy_provsql_mmap':      '/doxygen-c/html/MMappedCircuit_8cpp.html#a77b47980f1cc7b3e38ad65e15bda8118',
    # provsql_shmem – shared memory
    'provsql_shmem_request':     '/doxygen-c/html/provsql__shmem_8h.html#a6bd8422002b87f1cab0c60e4aa7a7101',
    'provsql_shmem_startup':     '/doxygen-c/html/provsql__shmem_8h.html#a7f431fc2ca237114d13ff1c19f7ab692',
    'provsql_shmem_lock_exclusive': '/doxygen-c/html/provsql__shmem_8h.html#a36adeebed75d77964c2886bf4718d8bc',
    'provsql_shmem_lock_shared': '/doxygen-c/html/provsql__shmem_8h.html#ae1cfc059b74073f9ee4e12f34793be64',
    'provsql_shmem_unlock':      '/doxygen-c/html/provsql__shmem_8h.html#a22c7757d55d371f7fe70c542341c0365',
    # provenance_evaluate_compiled
    'provenance_evaluate_compiled': '/doxygen-c/html/provenance__evaluate__compiled_8hpp.html#a4bf8b02981ab738526f4fe50799894ec',
    # Aggregation dispatch
    'getAggregationOperator':    '/doxygen-c/html/Aggregation_8h.html#a6f4361e91675b6d5fda821466ba599ea',
    'makeAggregator':            '/doxygen-c/html/Aggregation_8h.html#ad322b2be8077685d576affbc4d4b9aff',
    # C++ classes
    'BooleanCircuit':            '/doxygen-c/html/classBooleanCircuit.html',
    'GenericCircuit':            '/doxygen-c/html/classGenericCircuit.html',
    'WhereCircuit':              '/doxygen-c/html/classWhereCircuit.html',
    'WhereGate':                 '/doxygen-c/html/WhereCircuit_8h.html#ad1db0a23d0d94896d8008c8e65df2ece',
    'Semiring':                  '/doxygen-c/html/classsemiring_1_1Semiring.html',
    'CircuitException':          '/doxygen-c/html/classCircuitException.html',
    'dDNNF':                     '/doxygen-c/html/classdDNNF.html',
    'TreeDecomposition':         '/doxygen-c/html/classTreeDecomposition.html',
    'dDNNFTreeDecompositionBuilder': '/doxygen-c/html/classdDNNFTreeDecompositionBuilder.html',
    'MMappedCircuit':            '/doxygen-c/html/classMMappedCircuit.html',
    'GateInformation':           '/doxygen-c/html/structGateInformation.html',
    'MMappedUUIDHashTable':      '/doxygen-c/html/classMMappedUUIDHashTable.html',
    'MMappedVector':             '/doxygen-c/html/classMMappedVector.html',
    'Aggregator':                '/doxygen-c/html/structAggregator.html',
    'SumAgg':                    '/doxygen-c/html/structSumAgg.html',
    'MinAgg':                    '/doxygen-c/html/structMinAgg.html',
    'AvgAgg':                    '/doxygen-c/html/structAvgAgg.html',
    'agg_token':                 '/doxygen-c/html/structagg__token.html',
    'provsqlSharedState':        '/doxygen-c/html/structprovsqlSharedState.html',
    'SemiringException':         '/doxygen-c/html/classsemiring_1_1SemiringException.html',
    'BoolExpr':                  '/doxygen-c/html/classsemiring_1_1BoolExpr.html',
    'Boolean':                   '/doxygen-c/html/classsemiring_1_1Boolean.html',
    'Counting':                  '/doxygen-c/html/classsemiring_1_1Counting.html',
    'IntervalUnion':             '/doxygen-c/html/classsemiring_1_1IntervalUnion.html',
    # Enums and types
    'AggregationOperator':       '/doxygen-c/html/Aggregation_8h.html#a07e6885296f8f80441d5428bcf72af5a',
    'gate_type':                 '/doxygen-c/html/provsql__utils_8h.html#a8266c44a6cbf9e08d5f2b12cd3c3d92f',
    # Other functions
    'getGenericCircuit':         '/doxygen-c/html/CircuitFromMMap_8h.html#aea0e3c624d65cc59c68d313fbe0306af',
    'getBooleanCircuit':         '/doxygen-c/html/CircuitFromMMap_8h.html#a66a011a61d08d6fd604c4668a62d46d0',
    'provenance_evaluate_compiled_internal': '/doxygen-c/html/provenance__evaluate__compiled_8cpp.html#a3df67864ec62b62e0b10e5a3d7945c21',
    # Macros
    'STARTWRITEM':               '/doxygen-c/html/provsql__mmap_8h.html#a71fa51d40b2e5caeaf49eaf95b85033a',
    'ADDWRITEM':                 '/doxygen-c/html/provsql__mmap_8h.html#a8ff2a88528de32f06edc2c2df8aec35c',
    'SENDWRITEM':                '/doxygen-c/html/provsql__mmap_8h.html#a97801fbf53859b521789af0fe79632d8',
    # BooleanCircuit methods
    'BooleanCircuit::independentEvaluation': '/doxygen-c/html/classBooleanCircuit.html#aec2e2de236b6ba8915e2088ae3bfa256',
    'BooleanCircuit::possibleWorlds':        '/doxygen-c/html/classBooleanCircuit.html#a211a22d87946d2c2878f5da2cd28109c',
    'BooleanCircuit::monteCarlo':            '/doxygen-c/html/classBooleanCircuit.html#a85ca1a4d91d62aa1b4660c42b31ceadd',
    'BooleanCircuit::karpLuby':              '/doxygen-c/html/classBooleanCircuit.html#a655b427b6fec576d3085d36071d774b9',
    'BooleanCircuit::karpLubyStopping':      '/doxygen-c/html/classBooleanCircuit.html#a2eab13cfe78e93d4e19e45de9bc79bdb',
    'BooleanCircuit::dnfShape':              '/doxygen-c/html/classBooleanCircuit.html#adfdc333e621ea0644b92aa9cf4aa9f2a',
    'BooleanCircuit::wmcCount':              '/doxygen-c/html/classBooleanCircuit.html#a82366627e2e907cf56ae4b6d28812eb6',
    'BooleanCircuit::compilation':           '/doxygen-c/html/classBooleanCircuit.html#a667b05ef1cfb933d2cae73692e761786',
    'BooleanCircuit::makeDD':                '/doxygen-c/html/classBooleanCircuit.html#a699b0537bdaf692ff18e36ad32064d6e',
    'BooleanCircuit::makeDDByName':          '/doxygen-c/html/classBooleanCircuit.html#ad7a7837d2eebfc934c3e9b5f1ae1f41b',
    'BooleanCircuit::sieve':                 '/doxygen-c/html/classBooleanCircuit.html#a1f64ce454dedf3e9cfc767454d38a5db',
    'provsql::makeDDAuto':                   '/doxygen-c/html/namespaceprovsql.html#af9c3efa1011d015722a158c4bfbef0e3',
    'runHavingAlwaysTrueRewriter':           '/doxygen-c/html/namespaceprovsql.html#af882ddbffa805395b9c2f6b85308ea85',
    'dDNNF::probabilityEvaluation':          '/doxygen-c/html/classdDNNF.html#a3c62965b37ba9e45f59fee50f432eb6c',
    'dDNNF::shapley':                        '/doxygen-c/html/classdDNNF.html#a8f101e081f8e8a8c72b2379dfa9a001f',
    'dDNNF::banzhaf':                        '/doxygen-c/html/classdDNNF.html#a92f93d9b218dc575ea4875a13588627a',
    'dDNNF::makeSmooth':                     '/doxygen-c/html/classdDNNF.html#a794e4aeb3d90d0a64256684ea9f9435a',
    'dDNNF::makeGatesBinary':                '/doxygen-c/html/classdDNNF.html#a7f10e16db401187a3b8ab69ecc2afa42',
    'dDNNF::condition':                      '/doxygen-c/html/classdDNNF.html#a346a7c002cd94842b6553d3727c5e9b3',
    'dDNNF::shapley_alpha':                  '/doxygen-c/html/classdDNNF.html#a822375c67b333b1315353f8e12d436d9',
    'dDNNF::shapley_delta':                  '/doxygen-c/html/classdDNNF.html#ae3f15850d0d376b543037bc132810da4',
    'dDNNF::banzhaf_internal':               '/doxygen-c/html/classdDNNF.html#a36f3d2866cd8a1076cf6bd9e9e729179',
    'compute_expectation':                   '/doxygen-c/html/namespaceprovsql.html#ae7b04c5e1aee7a1dc9fd92576786689c',
    'analytical_mean':                       '/doxygen-c/html/namespaceprovsql.html#ad88d76a7b04d884f55767ad2d3426870',
    'parse_distribution_spec':               '/doxygen-c/html/namespaceprovsql.html#acb4c29b0d3026cb1c3c1ad0764767b20',
    'monteCarloRV':                          '/doxygen-c/html/namespaceprovsql.html#ad3b5f2fc7a0f0b0da8a1e10cd2523852',
    'try_truncated_closed_form_sample':      '/doxygen-c/html/namespaceprovsql.html#ad3dfe787a2405f62619971ed5161b990',
    'CircuitFromMMap::applyLoadTimeSimplification': '/doxygen-c/html/CircuitFromMMap_8cpp.html#af118aedd9ef6148318f9ffbc503bb5bc',
    'runHybridSimplifier':                   '/doxygen-c/html/namespaceprovsql.html#aa5ea6b1bb8b2d9726a1f0bc508fa8711',
    'runHybridDecomposer':                   '/doxygen-c/html/namespaceprovsql.html#aee7188561c88f26a6474f97836af0214',
    'runRangeCheck':                         '/doxygen-c/html/namespaceprovsql.html#a56791cfa12bc119d18cfe076800b7631',
    'runAnalyticEvaluator':                  '/doxygen-c/html/namespaceprovsql.html#a182b948d866ea4987a9f60e764b32f2b',
    'runAggMarginalEvaluator':               '/doxygen-c/html/namespaceprovsql.html#a1f4c8b0ac5459572c6d92050181e247f',
    'runCountCmpEvaluator':                  '/doxygen-c/html/namespaceprovsql.html#a202da174e018e993ce6e351f6c7119a1',
    'runMinMaxCmpEvaluator':                 '/doxygen-c/html/namespaceprovsql.html#ab2bf8867a429b145000af10a18f4a88f',
    'runSumCmpEvaluator':                    '/doxygen-c/html/namespaceprovsql.html#ae23e77472355e84f31973703ce94b153',
    'GenericCircuit::resolveCmpToBernoulli': '/doxygen-c/html/classGenericCircuit.html#aaeee2a77e24f089ef526797f4b1daff1',
    'BooleanCircuit::interpretAsDD':         '/doxygen-c/html/classBooleanCircuit.html#a16a0f5a4e7b3c65afd2cee3747cb1c9e',
    'BooleanCircuit::parsePaniniDD':         '/doxygen-c/html/classBooleanCircuit.html#a6193c5268eb21297ff2ffb7681e16580',
    'dDNNF::simplify':                       '/doxygen-c/html/classdDNNF.html#a6cfc6e47106f1a7a2c7149933f01f6de',
    'dDNNFTreeDecompositionBuilder::builddDNNF': '/doxygen-c/html/classdDNNFTreeDecompositionBuilder.html#a576d126fe1e385a20c0522322bec82ef',
    'getJointCircuit':                       '/doxygen-c/html/CircuitFromMMap_8h.html#aa005f0d1643bf481ed57ee2bc3134f20',
    'applyProbabilisticSimplification':      '/doxygen-c/html/CircuitFromMMap_8h.html#a45c03f959e96a30d121f2083d2ef9ab8',
    'shapley_internal':                      '/doxygen-c/html/shapley_8cpp.html#a4703d29e438b3454874017304a945d67',
    # CircuitCache
    'CircuitCache':                          '/doxygen-c/html/classCircuitCache.html',
    'CircuitCache::insert':                  '/doxygen-c/html/classCircuitCache.html#a9485b5217b632c047ab95e6aaf70f819',
    'circuit_cache_create_gate':             '/doxygen-c/html/circuit__cache_8h.html#a2210995d5ce3cd7f3d160abc8f8e1acf',
    'circuit_cache_get_type':                '/doxygen-c/html/circuit__cache_8h.html#a02ad2ad53de11ae321b83c29854d5f77',
    'circuit_cache_get_children':            '/doxygen-c/html/circuit__cache_8h.html#a0a088536b890aa34c75b319f4484ee03',
    # probability_evaluate.cpp
    'probability_evaluate':          '/doxygen-c/html/probability__evaluate_8cpp.html#a1246fa7f0dbe0f320cfa7b67dfebaa5f',
    'probability_evaluate_internal': '/doxygen-c/html/probability__evaluate_8cpp.html#a3c8a974fa0c6ddff614930936d2d791e',
    'BooleanCircuit::evaluateCertifiedIsland': '/doxygen-c/html/classBooleanCircuit.html#a536eb5b2102a8b41213547ed74871116',
    'BooleanCircuit::rewriteMultivaluedGates': '/doxygen-c/html/classBooleanCircuit.html#a90ff865c9963480f00000d62c6c37c2f',
    'BooleanCircuit::rewriteMultivaluedGatesRec': '/doxygen-c/html/classBooleanCircuit.html#a3f6c1d03227119c7f4886cbf34090022',
    'BooleanCircuit::TseytinCNF':   '/doxygen-c/html/classBooleanCircuit.html#a5fb5536b66742bb6d68aa1820ee8cba2',
    'GenericCircuit::evaluate':  '/doxygen-c/html/classGenericCircuit.html#a381ed1600016af2d4740834c739fbce2',
    'TreeDecomposition::MAX_TREEWIDTH': '/doxygen-c/html/classTreeDecomposition.html#ab09a529b1ef0e64fecf2260345c795d3',
    'TreeDecomposition::makeFriendly': '/doxygen-c/html/classTreeDecomposition.html#ad4ddde20abe4dae4f282945c3b666b05',
    # DotCircuit
    'DotCircuit::render':        '/doxygen-c/html/classDotCircuit.html#aef126e92723bd4f229e656c4e8ff704e',
    # External-tool helpers
    'run_external_tool':         '/doxygen-c/html/external__tool_8cpp.html#a0fc04107a884e66f0393356432a354c2',
    'find_external_tool':        '/doxygen-c/html/external__tool_8cpp.html#afc4e5f1da9e5c67b5476d87a80726739',
    'format_external_tool_status': '/doxygen-c/html/external__tool_8cpp.html#a9dea3c210f8e5188da8c3d56d6d21f2a',
    # Global state
    'provsql_interrupted':       '/doxygen-c/html/provsql__utils_8h.html#a98a087a83e4f8c263311b390cc5bc395',
    'provsql_poll_interrupt':    '/doxygen-c/html/provsql__interrupt_8h.html#ad950d0930fbe0d1d9a76ebb886065889',
    'provsql_sigint_handler':    '/doxygen-c/html/provsql__interrupt_8h.html#a50ae2bf4e678473dc221d2a0f88a79b2',
    'provsql_cancel_if_interrupted': '/doxygen-c/html/provsql__interrupt_8h.html#a6361c58bf4f0ce82407246e84ba3a96e',
    'provsql_interrupt_scope':   '/doxygen-c/html/classprovsql__interrupt__scope.html',
    # Error reporting macros
    'provsql_error':             '/doxygen-c/html/provsql__error_8h.html#aad553d1e9e68bc5ad84b4a1d3a5302d1',
    'provsql_warning':           '/doxygen-c/html/provsql__error_8h.html#ae09e94e07fbfb516602a4107a22f585f',
    'provsql_notice':            '/doxygen-c/html/provsql__error_8h.html#afbe294b31b29e4751ea314a56f55c34d',
    'provsql_log':               '/doxygen-c/html/provsql__error_8h.html#ab9cf852f1266fcb34de6de14df33a9f9',
}


def setup(app):
    from docutils import nodes

    def sqlfunc_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        key = text.rstrip('()')
        url = _SQL_FUNC_MAP.get(key)
        lit = nodes.literal(text, text)
        if url:
            ref = nodes.reference('', '', internal=False, refuri=url)
            ref += lit
            return [ref], []
        return [lit], []

    def cfunc_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        key = text.rstrip('()')
        url = _C_FUNC_MAP.get(key)
        lit = nodes.literal(text, text)
        if url:
            ref = nodes.reference('', '', internal=False, refuri=url)
            ref += lit
            return [ref], []
        return [lit], []

    def cfile_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        # Compute Doxygen URL from filename: _ -> __, . -> _8
        base, ext = text.rsplit('.', 1)
        doxy_name = base.replace('_', '__') + '_8' + ext + '.html'
        url = '/doxygen-c/html/' + doxy_name
        lit = nodes.literal(text, text)
        ref = nodes.reference('', '', internal=False, refuri=url)
        ref += lit
        return [ref], []

    def sqlfile_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        # Same encoding as cfile but pointing at the SQL Doxygen output.
        base, ext = text.rsplit('.', 1)
        doxy_name = base.replace('_', '__') + '_8' + ext + '.html'
        url = '/doxygen-sql/html/' + doxy_name
        lit = nodes.literal(text, text)
        ref = nodes.reference('', '', internal=False, refuri=url)
        ref += lit
        return [ref], []

    def sc_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        return [nodes.inline(rawtext, text, classes=['smallcaps'])], []

    # :fa:`bolt` -- an inline Font Awesome icon mirroring the icon Studio
    # shows on the corresponding button or action (the FA stylesheet is
    # pulled in via html_css_files).  HTML-only; other builders drop it.
    def fa_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        # :fa:`bolt` is solid; an explicit style prefix selects another
        # FA style, e.g. :fa:`fab markdown` for the brand icon.
        parts = text.split()
        style, icon = parts if len(parts) == 2 else ('fas', parts[0])
        html = '<i class="%s fa-%s" aria-hidden="true"></i>' % (style, icon)
        return [nodes.raw(rawtext, html, format='html')], []

    # :msg:`HELLO` -- a KCMCP message-type name, rendered as monospace
    # (like a literal) and hyperlinked to the section describing that
    # message type.  Same-page fragment links to the `.. _kcmcp-...:`
    # targets defined in dev/kc-server-protocol.rst (whose explicit labels
    # produce stable `id="kcmcp-..."` anchors).  We build the reference
    # directly -- as the cfunc/cfile roles do -- rather than via a
    # std :ref:, because an explicit :ref: drops the literal child and
    # loses the monospace styling.
    _MSG_LABELS = {
        'HELLO':    'kcmcp-hello',
        'REQUEST':  'kcmcp-request',
        'RESULT':   'kcmcp-result',
        'ERROR':    'kcmcp-error',
        'PROGRESS': 'kcmcp-progress',
        'CANCEL':   'kcmcp-cancel',
        'PING':     'kcmcp-liveness',
        'PONG':     'kcmcp-liveness',
        'BYE':      'kcmcp-liveness',
    }

    def msg_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        lit = nodes.literal(text, text)
        label = _MSG_LABELS.get(text)
        if not label:
            return [lit], []
        ref = nodes.reference('', '', internal=True, refuri='#' + label)
        ref += lit
        return [ref], []

    app.add_role('sqlfunc', sqlfunc_role)
    app.add_role('cfunc', cfunc_role)
    app.add_role('cfile', cfile_role)
    app.add_role('sqlfile', sqlfile_role)
    app.add_role('sc', sc_role)
    app.add_role('fa', fa_role)
    app.add_role('msg', msg_role)
    return {'version': '0.1', 'parallel_read_safe': True}
