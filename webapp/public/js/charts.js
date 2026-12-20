'use strict';

/**
 * Make NVD3 tooltips safe by default: render header, key, value, percent, and
 * footer fields via textContent instead of NVD3's default innerHTML builder.
 */
(function () {
    if (typeof nv === 'undefined' || !nv.models || !nv.models.tooltip || nv.models.tooltip._domjudgeSafe) {
        return;
    }

    const originalTooltip = nv.models.tooltip;

    function safeTooltip() {
        const tooltip = originalTooltip.apply(this, arguments);
        tooltip.contentGenerator(function (d, elem) {
            elem.textContent = '';
            if (d === null) {
                return false;
            }

            const container = d3.select(elem);
            const table = container.append('table');
            if (tooltip.headerEnabled()) {
                table.append('thead')
                    .append('tr')
                    .append('td')
                    .attr('colspan', 3)
                    .append('strong')
                    .classed('x-value', true)
                    .text(tooltip.headerFormatter()(d.value));
            }

            const tbody = table.append('tbody');
            const rows = tbody.selectAll('tr')
                .data(d.series || [])
                .enter()
                .append('tr')
                .classed('highlight', function (p) { return !!p.highlight; });

            rows.append('td')
                .classed('legend-color-guide', true)
                .append('div')
                .style('background-color', function (p) { return p.color; });

            rows.append('td')
                .classed('key', true)
                .classed('total', function (p) { return !!p.total; })
                .text(function (p, i) { return tooltip.keyFormatter()(p.key, i); });

            rows.append('td')
                .classed('value', true)
                .text(function (p, i) { return tooltip.valueFormatter()(p.value, i, p); });

            rows.filter(function (p) { return p.percent !== undefined; })
                .append('td')
                .classed('percent', true)
                .text(function (p) { return '(' + d3.format('%')(p.percent) + ')'; });

            rows.selectAll('td').each(function (p) {
                if (p.highlight) {
                    const opacityScale = d3.scale.linear().domain([0, 1]).range(['#fff', p.color]);
                    d3.select(this)
                        .style('border-bottom-color', opacityScale(0.6))
                        .style('border-top-color', opacityScale(0.6));
                }
            });

            if (d.footer !== undefined) {
                container.append('div')
                    .classed('footer', true)
                    .text(d.footer);
            }

            return false;
        });
        return tooltip;
    }

    safeTooltip._domjudgeSafe = true;
    nv.models.tooltip = safeTooltip;
})();

/**
 * Configure a custom NVD3 tooltip built directly on the tooltip DOM element
 * so user-controlled values are never parsed as HTML.
 */
function setChartTooltip(chart, build) {
    chart.tooltip.contentGenerator(function (obj, elem) {
        elem.textContent = '';
        build(obj, d3.select(elem));
        return false;
    });
}
